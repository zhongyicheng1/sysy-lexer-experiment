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

namespace ME
{
    namespace
    {
        // 一个自然循环的描述：循环头、preheader、循环块集合、
        // 循环内写过的指针、是否含 call，以及条件分支内部的目标块。
        struct LoopInfo
        {
            size_t              header = 0;
            size_t              preheader = 0;
            std::set<size_t>    blocks;
            std::set<Operand*>  storedPtrs;
            std::set<size_t>    conditionalTargets;
            bool                hasCall = false;
            int                 headerDfn = 0;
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

    // 目的：把循环中每次迭代都不变的计算移到循环外。
    // 流程：
    //   1. 用 CFG 的 DFS 树找回边，构造自然循环；
    //   2. 为每个循环寻找唯一 preheader；
    //   3. 收集循环内 store 目标、call 和条件分支内部块；
    //   4. 从循环内指令中递归判断不变量，并尝试移动到 preheader。
    // 注意：load 只在无 call、无同名 store 且为标量地址时外提；
    //       条件分支内部的除法、除零常量也不外提。
    void LICMPass::runOnFunction(Function& function)
    {
        auto* cfg = Analysis::AM.get<Analysis::CFG>(function);
        const size_t n = cfg->G_id.size();
        if (n == 0) return;

        // 第一步：DFS 树。dfn 是进入时间，parent 是 DFS 父亲，
        // isAncestor 通过不断沿 parent 上走判断祖先关系。
        std::vector<int> dfn(n, -1), parent(n, -1);
        int              timer = 0;

        std::function<void(int)> dfs = [&](int u) {
            dfn[u] = timer++;
            for (int v : cfg->G_id[u])
            {
                if (v < 0 || static_cast<size_t>(v) >= n || dfn[v] != -1) continue;
                parent[v] = u;
                dfs(v);
            }
        };
        dfs(0);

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
                const bool backEdge = (static_cast<size_t>(v) == u) ||
                                      (dfn[v] < dfn[u] && isAncestor(v, static_cast<int>(u)));
                if (!backEdge) continue;

                size_t header = static_cast<size_t>(v);
                auto&  loop   = loops[header];
                loop.header   = header;
                loop.headerDfn = dfn[header];
                loop.blocks.insert(header);

                std::vector<size_t> work;
                if (loop.blocks.insert(u).second) work.push_back(u);

                while (!work.empty())
                {
                    size_t x = work.back();
                    work.pop_back();
                    for (int p : cfg->invG_id[x])
                    {
                        if (p < 0 || static_cast<size_t>(p) >= n || dfn[p] == -1) continue;
                        if (loop.blocks.insert(static_cast<size_t>(p)).second)
                            work.push_back(static_cast<size_t>(p));
                    }
                }
            }
        }

        // 第三步：建立“结果 -> 定义指令/所在块”和“指令 -> 所在块”的表，
        // 用于递归判断不变量。
        std::map<Operand*, Instruction*> defInst;
        std::map<Operand*, size_t>       defBlock;
        std::map<Instruction*, size_t>   instBlock;

        for (auto& [blockId, block] : function.blocks)
        {
            for (auto* inst : block->insts)
            {
                instBlock[inst] = blockId;
                if (auto* res = getResult(inst))
                {
                    defInst[res]  = inst;
                    defBlock[res] = blockId;
                }
            }
        }

        // 第四步：内层循环先处理，外层循环随后可以继续外提。
        // headerDfn 更大表示循环头更靠后，通常是内层循环。
        std::vector<LoopInfo*> order;
        for (auto& [header, loop] : loops) order.push_back(&loop);
        std::sort(order.begin(), order.end(), [](LoopInfo* a, LoopInfo* b) {
            return a->headerDfn > b->headerDfn;
        });

        for (int round = 0; round < 2; ++round)
        {
            for (auto* loop : order)
            {
                // 第五步：寻找 preheader。
                // preheader 必须是循环外唯一前驱，且只跳转到循环头。
                std::vector<size_t> outsidePreds;
                for (int p : cfg->invG_id[loop->header])
                {
                    if (p < 0 || static_cast<size_t>(p) >= n) continue;
                    if (!loop->blocks.count(static_cast<size_t>(p)))
                        outsidePreds.push_back(static_cast<size_t>(p));
                }
                if (outsidePreds.size() != 1) continue;

                const size_t pre = outsidePreds[0];
                if (cfg->G_id[pre].size() != 1 || cfg->G_id[pre][0] != loop->header) continue;
                loop->preheader = pre;

                // 收集循环内可能改变内存或控制流的信息：
                // store 目标用于阻止同名 load 外提；call 保守阻止 load 外提。
                loop->storedPtrs.clear();
                loop->hasCall = false;
                for (size_t b : loop->blocks)
                {
                    for (auto* inst : cfg->id2block[b]->insts)
                    {
                        if (inst->opcode == Operator::STORE)
                            loop->storedPtrs.insert(static_cast<StoreInst*>(inst)->ptr);
                        else if (inst->opcode == Operator::CALL)
                            loop->hasCall = true;
                    }
                }

                // 记录“位于条件分支内部”的块，避免把可能不执行的除法提前。
                // 循环头自己的两个后继（循环体入口/出口）不算嵌套条件。
                loop->conditionalTargets.clear();
                auto labelId = [](Operand* op) -> size_t {
                    if (op && op->getType() == OperandType::LABEL)
                        return static_cast<LabelOperand*>(op)->lnum;
                    return static_cast<size_t>(-1);
                };
                for (size_t b : loop->blocks)
                {
                    auto* term = cfg->id2block[b]->insts.empty() ? nullptr : cfg->id2block[b]->insts.back();
                    if (!term || term->opcode != Operator::BR_COND) continue;
                    auto* br = static_cast<BrCondInst*>(term);
                    for (Operand* target : {br->trueTar, br->falseTar})
                    {
                        size_t id = labelId(target);
                        if (loop->blocks.count(id)) loop->conditionalTargets.insert(id);
                    }
                }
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

                std::set<Instruction*> hoisted;
                std::set<Instruction*> visiting;

                std::function<bool(Operand*)>      isInvariant;
                std::function<bool(Instruction*)>  tryHoist;

                auto isDirectScalarPtr = [&](Operand* ptr) -> bool {
                    // 只有直接指向标量 alloca/global 的指针才允许 load 外提。
                    if (!ptr) return false;
                    if (ptr->getType() == OperandType::GLOBAL) return true;
                    if (ptr->getType() != OperandType::REG) return false;

                    auto it = defInst.find(ptr);
                    if (it == defInst.end()) return false;
                    if (it->second->opcode != Operator::ALLOCA) return false;
                    return static_cast<AllocaInst*>(it->second)->dims.empty();
                };

                isInvariant = [&](Operand* op) -> bool {
                    // 操作数是立即数/全局量则不变；若由循环内指令定义，
                    // 则递归尝试把那条指令也提出来。
                    if (!op) return true;
                    if (op->getType() != OperandType::REG) return true;

                    auto it = defInst.find(op);
                    if (it == defInst.end()) return true;  // 函数参数等

                    Instruction* def = it->second;
                    if (hoisted.count(def)) return true;

                    auto bit = defBlock.find(op);
                    if (bit == defBlock.end()) return true;
                    if (!loop->blocks.count(bit->second)) return true;

                    return tryHoist(def);
                };

                tryHoist = [&](Instruction* inst) -> bool {
                    // 先排除不能外提的指令和循环内不安全的 load/除法，
                    // 再检查所有操作数是否不变，最后真正移动到 preheader。
                    if (!inst || hoisted.count(inst)) return true;
                    if (visiting.count(inst)) return false;

                    auto bit = instBlock.find(inst);
                    if (bit == instBlock.end() || !loop->blocks.count(bit->second)) return false;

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

                    if (inst->opcode == Operator::LOAD)
                    {
                        auto* load = static_cast<LoadInst*>(inst);
                        if (loop->hasCall) return false;
                        if (!isDirectScalarPtr(load->ptr)) return false;
                        if (loop->storedPtrs.count(load->ptr)) return false;
                    }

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

                    visiting.insert(inst);
                    for (auto* op : getInstructionOperands(inst))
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

                    auto* preBlock = cfg->id2block[loop->preheader];
                    auto  pos      = preBlock->insts.end();
                    if (!preBlock->insts.empty() && preBlock->insts.back()->isTerminator()) --pos;
                    preBlock->insts.insert(pos, inst);

                    instBlock[inst] = loop->preheader;
                    if (auto* res = getResult(inst)) defBlock[res] = loop->preheader;
                    hoisted.insert(inst);
                    return true;
                };

                for (size_t b : loop->blocks)
                {
                    std::vector<Instruction*> snapshot(cfg->id2block[b]->insts.begin(), cfg->id2block[b]->insts.end());
                    for (auto* inst : snapshot) tryHoist(inst);
                }
            }
        }
    }
}  // namespace ME
