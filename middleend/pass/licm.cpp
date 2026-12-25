#include <middleend/pass/licm.h>

#include <middleend/pass/analysis/analysis_manager.h>
#include <middleend/pass/analysis/cfg.h>
#include <middleend/pass/util/use_def.h>
#include <middleend/module/ir_function.h>
#include <middleend/module/ir_block.h>
#include <middleend/module/ir_instruction.h>
#include <middleend/module/ir_operand.h>

#include <algorithm>
#include <functional>
#include <map>
#include <set>
#include <vector>
//licm.cpp 通过 CFG 的 DFS 树找回边和自然循环，为循环找 preheader，收集内存/调用/条件分支信息，
// 递归判断哪些指令是循环不变量，并把安全的纯指令、load、除法移到 preheader。它只改变指令位置，不改变 CFG，目标是减少循环内重复计算。
/*1. 对 CFG 做 DFS，得到 dfn 和 parent
2. 识别回边，构造自然循环
3. 为每个循环找 preheader
4. 收集循环内：
     - store 的地址
     - 是否出现 call
     - 哪些块位于条件分支内部
5. 建立：
     结果 -> 定义指令
     结果 -> 定义块
     指令 -> 所在块
6. 对循环内指令判断：
     是否纯指令
     是否 load 且 load 安全
     操作数是否都是循环不变量
7. 如果不变量，移动到 preheader 的 terminator 之前
8. 内层循环先处理，外层循环可以继续处理*/
namespace ME
{
    namespace
    {
        // 一个自然循环的描述：循环头、preheader、循环块集合、
        // 循环内写过的指针、是否含 call，以及条件分支内部的目标块。
        struct LoopInfo
        {
            size_t              header = 0;// 循环头
            size_t              preheader = 0;// 循环前置块
            std::set<size_t>    blocks;// 循环内所有块
            std::set<Operand*>  storedPtrs; // 循环内 store 过的地址
            std::set<size_t>    conditionalTargets;// 条件分支内部的块
            bool                hasCall = false;// 循环内是否有 call
            int                 headerDfn = 0; // 循环头的 DFS 序号
        };

        // 目的：取指令定义的结果操作数，用于判断值是否在循环内定义。
        Operand* getResult(Instruction* inst)
        {
            switch (inst->opcode)
            {
                case Operator::LOAD: return static_cast<LoadInst*>(inst)->res;
                case Operator::ALLOCA: return static_cast<AllocaInst*>(inst)->res;
                case Operator::ADD:
                case Operator::SUB:
                case Operator::MUL:
                case Operator::DIV:
                case Operator::MOD:
                case Operator::FADD:
                case Operator::FSUB:
                case Operator::FMUL:
                case Operator::FDIV:
                case Operator::BITXOR:
                case Operator::BITAND:
                case Operator::SHL:
                case Operator::ASHR:
                case Operator::LSHR: return static_cast<ArithmeticInst*>(inst)->res;
                case Operator::ICMP: return static_cast<IcmpInst*>(inst)->res;
                case Operator::FCMP: return static_cast<FcmpInst*>(inst)->res;
                case Operator::GETELEMENTPTR: return static_cast<GEPInst*>(inst)->res;
                case Operator::CALL: return static_cast<CallInst*>(inst)->res;
                case Operator::PHI: return static_cast<PhiInst*>(inst)->res;
                case Operator::ZEXT: return static_cast<ZextInst*>(inst)->dest;
                case Operator::SITOFP: return static_cast<SI2FPInst*>(inst)->dest;
                case Operator::FPTOSI: return static_cast<FP2SIInst*>(inst)->dest;
                default: return nullptr;
            }
        }
    }  // namespace
    //preheader 是循环头前面的一个块，
    // 目的：把循环中每次迭代都不变的计算移到循环外。
    // 流程：
    /*LICMPass::runOnFunction
  1. 获取 CFG
  2. 对 CFG 做 DFS，得到 dfn 和 parent
  3. 找回边，构造自然循环
  4. 建立结果/指令/块的位置表
  5. 内层循环优先排序
  6. 对每个循环：
       找 preheader
       收集循环内 store/call/条件分支信息
       递归判断不变量
       把不变量移动到 preheader
  7. 最多两轮*/
    void LICMPass::runOnFunction(Function& function)
    {// 获取 CFG：后面用 G_id/invG_id 找回边、前驱和自然循环。
        auto* cfg = Analysis::AM.get<Analysis::CFG>(function);
        const size_t n = cfg->G_id.size();
        if (n == 0) return;

        // 第一步：DFS 树。dfn 是进入时间，parent 是 DFS 父亲，
            // dfn[u]    ：u 的进入时间，用来判断祖先关系。
    // parent[u] ：u 在 DFS 树中的父亲。
        // isAncestor 通过不断沿 parent 上走判断祖先关系。
        std::vector<int> dfn(n, -1), parent(n, -1);
        int              timer = 0;

        std::function<void(int)> dfs = [&](int u) {
            dfn[u] = timer++;
            for (int v : cfg->G_id[u])
            { // 忽略非法编号和已经访问过的后继。
                if (v < 0 || static_cast<size_t>(v) >= n || dfn[v] != -1) continue;
                parent[v] = u;
                dfs(v);
            }
        };
        dfs(0);
// 判断 a 是否是 b 的祖先：沿 b 的 parent 链向上走。
        auto isAncestor = [&](int a, int b) {
            while (b != -1)
            {
                if (b == a) return true;
                b = parent[b];
            }
            return false;
        };

        // 第二步：回边 -> 自然循环。
        // 若边 u -> v 满足 v 是 u 的祖先（或 u==v），则 v 是循环头；
        // 从 u 开始沿前驱反向收集所有能到达 v 的块，构成自然循环。
        std::map<size_t, LoopInfo> loops;

        for (size_t u = 0; u < n; ++u)
        {
            if (dfn[u] == -1) continue;
            for (int v : cfg->G_id[u])
            {
                if (v < 0 || static_cast<size_t>(v) >= n || dfn[v] == -1) continue;
             // 回边判断：
            //   v == u：自环；
            //   v 是 u 的祖先：后面的边回到了前面的块。
                const bool backEdge = (static_cast<size_t>(v) == u) ||
                                      (dfn[v] < dfn[u] && isAncestor(v, static_cast<int>(u)));
                if (!backEdge) continue;
            // v 是循环头。
                size_t header = static_cast<size_t>(v);
                auto&  loop   = loops[header];
                loop.header   = header;
                loop.headerDfn = dfn[header];
                loop.blocks.insert(header);
                 // 从回边起点 u 开始反向收集循环块
                std::vector<size_t> work;
                if (loop.blocks.insert(u).second) work.push_back(u);

                while (!work.empty())
                {
                    size_t x = work.back();
                    work.pop_back();
                    // 沿前驱反向走，把所有能回到 header 的块加入循环。
                    for (int p : cfg->invG_id[x])
                    {
                        if (p < 0 || static_cast<size_t>(p) >= n || dfn[p] == -1) continue;
                        if (loop.blocks.insert(static_cast<size_t>(p)).second)
                            work.push_back(static_cast<size_t>(p));
                    }
                }
            }
        }

    // ---------- 第三步：建立结果/指令/块的位置表 ----------
    // defInst[res]  ：定义操作数 res 的指令；
    // defBlock[res] ：定义 res 的指令所在块；
    // instBlock[inst]：指令所在块。
    // 后续判断“操作数是否在循环内定义”时要用。
        std::map<Operand*, Instruction*> defInst;
        std::map<Operand*, size_t>       defBlock;
        std::map<Instruction*, size_t>   instBlock;

        for (auto& [blockId, block] : function.blocks)
        {
            for (auto* inst : block->insts)
            {
                instBlock[inst] = blockId;
                if (auto* res = getResult(inst))// getResult 是辅助函数：取指令定义的结果操作数
                {
                    defInst[res]  = inst;
                    defBlock[res] = blockId;
                }
            }
        }

        // 第四步：内层循环先处理，外层循环随后可以继续外提。
        // headerDfn 更大表示循环头更靠后，通常是内层循环。
         // 先处理内层，外层后面还能继续外提。
        std::vector<LoopInfo*> order;
        for (auto& [header, loop] : loops) order.push_back(&loop);
        std::sort(order.begin(), order.end(), [](LoopInfo* a, LoopInfo* b) {
            return a->headerDfn > b->headerDfn;
        });//排序headerDfn 大的放前面，从而内层先处理
        // 两轮处理：先内层，再给外层一次继续外提的机会
        for (int round = 0; round < 2; ++round)
        {
            for (auto* loop : order)
            {
                // 第五步：寻找 preheader。
                // preheader 必须是循环外唯一前驱，且只跳转到循环头。
                std::vector<size_t> outsidePreds;
                for (int p : cfg->invG_id[loop->header])//这是循环头的所有前驱块编号遍历
                {
                    if (p < 0 || static_cast<size_t>(p) >= n) continue;//过滤循环内前驱
                    if (!loop->blocks.count(static_cast<size_t>(p)))
                        outsidePreds.push_back(static_cast<size_t>(p));
                }
                if (outsidePreds.size() != 1) continue;//要求循环外只有一个前驱，若不止一个则跳过
                //检查这个前驱只有一条后继，且这条后继就是 header
                const size_t pre = outsidePreds[0];
                if (cfg->G_id[pre].size() != 1 || cfg->G_id[pre][0] != loop->header) continue;
                loop->preheader = pre;//记录 preheader

                // 收集循环内可能改变内存或控制流的信息：
                // store 目标用于阻止同名 load 外提；call 保守阻止 load 外提。
            // ---------- 收集循环内内存/调用信息 ----------
            // storedPtrs：循环内写过的地址；
            // hasCall   ：循环内是否出现函数调用。
            // load 外提时要用这两种信息判断是否安全。

                loop->storedPtrs.clear();
                loop->hasCall = false;
                for (size_t b : loop->blocks)
                {
                    for (auto* inst : cfg->id2block[b]->insts)
                    {
                        if (inst->opcode == Operator::STORE)
                            loop->storedPtrs.insert(static_cast<StoreInst*>(inst)->ptr);
                        else if (inst->opcode == Operator::CALL)
                            loop->hasCall = true;//有store,call就标记
                    }
                }

                // 记录“位于条件分支内部”的块，避免把可能不执行的除法提前。
                // 循环头自己的两个后继（循环体入口/出口）不算嵌套条件。
                loop->conditionalTargets.clear();//conditionalTargets 主要用来阻止循环内的除法、取余被错误外提，条件类型下不能乱提，在后面乘除判断外移使用
                auto labelId = [](Operand* op) -> size_t {
                    if (op && op->getType() == OperandType::LABEL)
                        return static_cast<LabelOperand*>(op)->lnum;
                    return static_cast<size_t>(-1);
                };//把 LabelOperand 转成块编号。
                for (size_t b : loop->blocks)
                {
                    //1. 找每个循环块的 terminator
                    auto* term = cfg->id2block[b]->insts.empty() ? nullptr : cfg->id2block[b]->insts.back();
                    if (!term || term->opcode != Operator::BR_COND) continue;//2. 只处理条件分支
                    auto* br = static_cast<BrCondInst*>(term);//3. 取 true/false 两个目标
                    for (Operand* target : {br->trueTar, br->falseTar})
                    {
                        size_t id = labelId(target);//4. 目标在循环内才记录
                        // 目标在循环内，说明它可能处于条件分支下。
                        if (loop->blocks.count(id)) loop->conditionalTargets.insert(id);
                    }
                }
                            // 循环头自己的分支决定是否进入循环体/退出循环，
            // 当前实现不把它当作循环体内的“嵌套条件”。而不想把整个循环体入口都因为“循环头条件”而标记。，不提就会整个循环体乘除号都不行
                if (!cfg->id2block[loop->header]->insts.empty())
                {
                    auto* headerTerm = cfg->id2block[loop->header]->insts.back();
                    if (headerTerm->opcode == Operator::BR_COND)
                    {
                        auto* br = static_cast<BrCondInst*>(headerTerm);
                        loop->conditionalTargets.erase(labelId(br->trueTar));
                        loop->conditionalTargets.erase(labelId(br->falseTar));
                    }
                }
                 // 当前循环已经外提成功的指令。
                std::set<Instruction*> hoisted;
                 // 正在递归判断的指令，用于防止循环依赖导致无限递归。
                std::set<Instruction*> visiting;

                std::function<bool(Operand*)>      isInvariant;
                std::function<bool(Instruction*)>  tryHoist;
                // 判断指针是否直接指向标量 alloca/global。
                auto isDirectScalarPtr = [&](Operand* ptr) -> bool {
                    // 只有直接指向标量 alloca/global 的指针才允许 load 外提。
                    if (!ptr) return false;
                    // 全局变量地址。
                    if (ptr->getType() == OperandType::GLOBAL) return true;
                    //OperandType::REG 表示普通 SSA 寄存器/虚拟寄存器操作数
                    if (ptr->getType() != OperandType::REG) return false;// 只有 REG 才可能是 alloca 的结果。

                    auto it = defInst.find(ptr);//找到结果操作数 -> 定义它的指令
                    if (it == defInst.end()) return false;//说明这个 REG 的指针不是我们允许标量 alloca 定义的，不能外提 load。
                    // 指针必须由 ALLOCA 定义。
                    if (it->second->opcode != Operator::ALLOCA) return false;
                    // 只允许标量 alloca（dims 为空）。
                    return static_cast<AllocaInst*>(it->second)->dims.empty();
                };
                // 判断一个操作数在循环内是否保持不变。
                isInvariant = [&](Operand* op) -> bool {
                    // 操作数是立即数/全局量则不变；若由循环内指令定义，
                    // 则递归尝试把那条指令也提出来。
                    if (!op) return true;
                    if (op->getType() != OperandType::REG) return true; // 立即数、全局量等不是 REG，视为不变。

                    auto it = defInst.find(op);
                    if (it == defInst.end()) return true;  // 函数参数等没有定义指令，视为不变。

                    Instruction* def = it->second;
                    if (hoisted.count(def)) return true;// 已经外提的指令，对循环来说已经不变。

                    auto bit = defBlock.find(op);
                    if (bit == defBlock.end()) return true;//找不到循环内哪块定义的，就默认不变量
                    if (!loop->blocks.count(bit->second)) return true;// 定义在循环外的，视为不变。

                    return tryHoist(def);
                };
                 // 判断指令能否外提；可以则真正移动到 preheader。
                tryHoist = [&](Instruction* inst) -> bool {
                    // 先排除不能外提的指令和循环内不安全的 load/除法，
                    // 再检查所有操作数是否不变，最后真正移动到 preheader。
                    if (!inst || hoisted.count(inst)) return true;//非空且指令已经外移的
                    // 递归环保护。
                    if (visiting.count(inst)) return false;
                    //这条指令是否存在 且它是否在循环内

                    auto bit = instBlock.find(inst);
                    if (bit == instBlock.end() || !loop->blocks.count(bit->second)) return false;
                    // 不能外提的控制流/内存/栈分配指令。
                    switch (inst->opcode)
                    {
                        case Operator::PHI:
                        case Operator::STORE:
                        case Operator::CALL:
                        case Operator::ALLOCA:
                        case Operator::RET:
                        case Operator::BR_COND:
                        case Operator::BR_UNCOND: return false;
                        default: break;
                    }
                // load 安全条件：
                //   - 循环内没有 call；
                //   - 地址是直接标量 alloca/global；
                //   - 循环内没有写同一地址的 store。
                    if (inst->opcode == Operator::LOAD)
                    {
                        auto* load = static_cast<LoadInst*>(inst);
                        if (loop->hasCall) return false;
                        if (!isDirectScalarPtr(load->ptr)) return false;
                        if (loop->storedPtrs.count(load->ptr)) return false;
                    }
                                    // 除法/取余的安全条件：
                //   - 不在可能不执行的条件块内；
                //   - 除数是常量 0 时不提前执行。
                    if (inst->opcode == Operator::DIV || inst->opcode == Operator::MOD)
                    {
                        // 条件分支内部的除法可能受守卫，不提前执行
                        if (loop->conditionalTargets.count(bit->second)) return false;

                        auto* arith = static_cast<ArithmeticInst*>(inst);
                        if (!arith->rhs) return false;
                        if (arith->rhs->getType() == OperandType::IMMEI32 &&
                            static_cast<ImmeI32Operand*>(arith->rhs)->value == 0)
                            return false;
                    }
                    // 检查所有操作数是否都是循环不变量
                    /*1. 把当前指令加入 visiting，表示正在判断它
2. 取出当前指令使用的所有操作数
3. 对每个操作数调用 isInvariant
4. 有任何操作数不是不变量 -> 当前指令也不能外提
5. 判断结束，把当前指令从 visiting 移除*/
                    visiting.insert(inst);
                    for (auto* op : getInstructionOperands(inst))//得到当前指令使用的操作数
                    {
                        if (!isInvariant(op))
                        {
                            visiting.erase(inst);
                            return false;
                        }
                    }
                    visiting.erase(inst);

                    // 真正移动：从原块摘下，插到 preheader 的 terminator 之前。
                    // 插入后更新 instBlock/defBlock，便于后续指令引用这个新位置。
                    auto* srcBlock = cfg->id2block[bit->second];
                    auto  sit      = std::find(srcBlock->insts.begin(), srcBlock->insts.end(), inst);
                    if (sit == srcBlock->insts.end()) return true;
                    srcBlock->insts.erase(sit);
                     // 插入到 preheader 的 terminator 之前。
                    auto* preBlock = cfg->id2block[loop->preheader];
                    auto  pos      = preBlock->insts.end();
                    if (!preBlock->insts.empty() && preBlock->insts.back()->isTerminator()) --pos;
                    preBlock->insts.insert(pos, inst);
                    // 更新位置表，让后续递归判断知道指令已经不在循环内。
                    instBlock[inst] = loop->preheader;
                    if (auto* res = getResult(inst)) defBlock[res] = loop->preheader;
                    hoisted.insert(inst);
                    return true;
                };
                            // 遍历循环内每个块的指令副本，尝试外提。
            // 使用 snapshot 避免移动指令导致原 deque 迭代器失效。
                for (size_t b : loop->blocks)
                {
                    std::vector<Instruction*> snapshot(cfg->id2block[b]->insts.begin(), cfg->id2block[b]->insts.end());
                    for (auto* inst : snapshot) tryHoist(inst);
                }
            }
        }
    }
}  // namespace ME
