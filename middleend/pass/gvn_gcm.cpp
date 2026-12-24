#include <middleend/pass/gvn_gcm.h>

#include <middleend/pass/analysis/analysis_manager.h>
#include <middleend/pass/analysis/cfg.h>
#include <middleend/pass/analysis/dominfo.h>
#include <middleend/pass/util/use_def.h>
#include <middleend/module/ir_function.h>
#include <middleend/module/ir_block.h>
#include <middleend/module/ir_instruction.h>
#include <middleend/module/ir_operand.h>

#include <algorithm>
#include <deque>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace ME
{
    namespace
    {
        // 目的：取指令定义的结果操作数。
        // GCM 需要知道一条指令的结果被哪些地方使用，这个函数用于建表。
        Operand* resultOf(Instruction* inst)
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

        // 目的：把操作数转成字符串，参与表达式 key 的构造。
        std::string opKey(Operand* op) { return op ? op->toString() : "null"; }

        // 目的：为一条纯标量表达式生成全局唯一的规范化 key。
        // 包含 opcode、类型、比较条件，并对交换律运算排序操作数。
        std::string makeExprKey(Instruction* inst)
        {
            std::string key = std::to_string(static_cast<int>(inst->opcode)) + "|";

            switch (inst->opcode)
            {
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
                case Operator::LSHR:
                {
                    auto*       arith = static_cast<ArithmeticInst*>(inst);
                    std::string a     = opKey(arith->lhs);
                    std::string b     = opKey(arith->rhs);
                    bool        commutative = inst->opcode == Operator::ADD || inst->opcode == Operator::MUL ||
                                       inst->opcode == Operator::FADD || inst->opcode == Operator::FMUL ||
                                       inst->opcode == Operator::BITAND || inst->opcode == Operator::BITXOR;
                    if (commutative && a > b) std::swap(a, b);
                    key += std::to_string(static_cast<int>(arith->dt)) + ":" + a + "," + b;
                    break;
                }
                case Operator::ICMP:
                {
                    auto*       cmp = static_cast<IcmpInst*>(inst);
                    std::string a   = opKey(cmp->lhs);
                    std::string b   = opKey(cmp->rhs);
                    bool commutative = cmp->cond == ICmpOp::EQ || cmp->cond == ICmpOp::NE;
                    if (commutative && a > b) std::swap(a, b);
                    key += std::to_string(static_cast<int>(cmp->dt)) + ":" +
                           std::to_string(static_cast<int>(cmp->cond)) + ":" + a + "," + b;
                    break;
                }
                case Operator::FCMP:
                {
                    auto*       cmp = static_cast<FcmpInst*>(inst);
                    std::string a   = opKey(cmp->lhs);
                    std::string b   = opKey(cmp->rhs);
                    bool commutative = cmp->cond == FCmpOp::OEQ || cmp->cond == FCmpOp::ONE;
                    if (commutative && a > b) std::swap(a, b);
                    key += std::to_string(static_cast<int>(cmp->dt)) + ":" +
                           std::to_string(static_cast<int>(cmp->cond)) + ":" + a + "," + b;
                    break;
                }
                case Operator::ZEXT:
                {
                    auto* z = static_cast<ZextInst*>(inst);
                    key += std::to_string(static_cast<int>(z->from)) + ":" +
                           std::to_string(static_cast<int>(z->to)) + ":" + opKey(z->src);
                    break;
                }
                case Operator::SITOFP:
                {
                    auto* c = static_cast<SI2FPInst*>(inst);
                    key += opKey(c->src);
                    break;
                }
                case Operator::FPTOSI:
                {
                    auto* c = static_cast<FP2SIInst*>(inst);
                    key += opKey(c->src);
                    break;
                }
                case Operator::GETELEMENTPTR:
                {
                    auto* g = static_cast<GEPInst*>(inst);
                    key += std::to_string(static_cast<int>(g->dt)) + ":";
                    for (int d : g->dims) key += std::to_string(d) + "x";
                    key += ":" + opKey(g->basePtr);
                    for (auto* idx : g->idxs) key += "," + opKey(idx);
                    break;
                }
                default: key += "unknown"; break;
            }
            return key;
        }

        // 目的：判断指令是否是可安全移动/复用的纯标量表达式。
        // 这里不包含 load/store/call，避免把内存副作用带进 GVN 表。
        bool isPureScalar(Instruction* inst)
        {
            switch (inst->opcode)
            {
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
                case Operator::LSHR:
                case Operator::ICMP:
                case Operator::FCMP:
                case Operator::ZEXT:
                case Operator::SITOFP:
                case Operator::FPTOSI:
                case Operator::GETELEMENTPTR: return true;
                default: return false;
            }
        }

        // 目的：判断指令能否做 GCM 外提。
        // 除法和取余可能因除零产生 trap/异常，当前实现不做跨分支推测提升。
        bool safeToHoist(Instruction* inst)
        {
            if (!isPureScalar(inst)) return false;
            if (inst->opcode == Operator::DIV || inst->opcode == Operator::MOD) return false;
            return true;
        }
    }  // namespace

    // 目的：在支配树范围内做 GVN，并把重复的纯标量表达式提升到公共支配块。
    // 流程：
    //   1. 使用 DomInfo 提供的 idom/dom_tree，并计算支配树深度；
    //   2. 沿支配树做带作用域的 GVN，复用支配范围内已有表达式；
    //   3. 将重复表达式的定义提升到各组定义块的 LCA；
    //   4. 多轮迭代，直到没有新的可合并/可提升表达式。
    // 注意：当前只处理标量纯表达式，不处理 load/store 等内存操作。
    void GVNGCMpass::runOnFunction(Function& function)
    {
        auto* cfg = Analysis::AM.get<Analysis::CFG>(function);
        const size_t n = cfg->G_id.size();
        if (n == 0) return;

        // 第一步：统一使用 DomInfo，避免在 GVN/GCM 内重复实现支配树。
        auto* domInfo = Analysis::AM.get<Analysis::DomInfo>(function);
        if (!domInfo) return;

        const auto& idom     = domInfo->getImmDom();
        const auto& domTree  = domInfo->getDomTree();
        if (idom.empty() || idom[0] != 0) return;

        // 由支配树计算深度，供 LCA 使用：根为入口 Block0。
        std::vector<int> domDepth(n, 0);
        std::vector<char> depthSeen(n, 0);
        std::vector<int> depthStack;
        depthSeen[0] = 1;
        depthStack.push_back(0);
        while (!depthStack.empty())
        {
            int u = depthStack.back();
            depthStack.pop_back();
            if (u < 0 || static_cast<size_t>(u) >= domTree.size()) continue;
            for (int child : domTree[u])
            {
                if (child < 0 || static_cast<size_t>(child) >= n) continue;
                if (depthSeen[child]) continue;
                depthSeen[child] = 1;
                domDepth[child] = domDepth[u] + 1;
                depthStack.push_back(child);
            }
        }

        // 判断 a 是否支配 b：沿 b 的 idom 链向上走，直到碰到 a 或根。
        auto dominates = [&](int a, int b) -> bool {
            if (a < 0 || b < 0) return false;
            while (b != -1)
            {
                if (b == a) return true;
                if (static_cast<size_t>(b) >= idom.size()) return false;
                int next = idom[b];
                if (next == b) break;
                b = next;
            }
            return false;
        };

        // 第二步：支配树作用域内的 GVN。
        // table 是当前支配路径上可用的表达式，undo 记录进入本块时新增的项，
        // 离开块时撤销，保证表达式只在支配范围内复用。
        std::map<std::string, Operand*> table;
        std::vector<std::string>        undo;
        std::set<Instruction*>          dead;

        // 迭代版支配树 DFS，避免深递归。
        std::vector<std::pair<int, int>> st;
        std::vector<size_t>              marks(n, 0);
        st.push_back({0, 0});

        while (!st.empty())
        {
            auto [id, phase] = st.back();
            st.pop_back();

            if (phase == 0)
            {
                marks[id] = undo.size();

                auto bit = cfg->id2block.find(static_cast<size_t>(id));
                if (bit != cfg->id2block.end())
                {
                    for (auto* inst : bit->second->insts)
                    {
                        if (!isPureScalar(inst)) continue;
                        Operand* res = resultOf(inst);
                        if (!res) continue;

                        std::string key = makeExprKey(inst);
                        auto        it  = table.find(key);
                        if (it != table.end())
                        {
                            replaceAllUses(function, res, it->second);
                            dead.insert(inst);
                        }
                        else
                        {
                            table[key] = res;
                            undo.push_back(key);
                        }
                    }
                }

                st.push_back({id, 1});
                if (static_cast<size_t>(id) < domTree.size())
                {
                    const auto& children = domTree[id];
                    for (auto it = children.rbegin(); it != children.rend(); ++it)
                        st.push_back({*it, 0});
                }
            }
            else
            {
                while (undo.size() > marks[id])
                {
                    table.erase(undo.back());
                    undo.pop_back();
                }
            }
        }

        eraseInstructions(function, dead);

        // ---------- 2. GCM：把分支间重复的纯标量表达式提升到 LCA ----------
        // 重复多轮：第一次可能把字面量计算提到 LCA，第二次才能合并依赖它的表达式
        for (int gcmIter = 0; gcmIter < 3; ++gcmIter)
        {
        std::map<Instruction*, size_t> blockOf;
        std::map<Operand*, size_t>     defBlock;
        std::map<Operand*, Instruction*> defInst;

        for (auto& [blockId, block] : function.blocks)
        {
            for (auto* inst : block->insts)
            {
                blockOf[inst] = blockId;
                if (auto* res = resultOf(inst))
                {
                    defBlock[res] = blockId;
                    defInst[res]  = inst;
                }
            }
        }

        // 第三步：GCM 需要计算多个定义块的最近公共支配块。
        // 用 domDepth 把两个块提升到同深度，再一起沿 idom 向上直到相等。
        auto lca = [&](int a, int b) {
            if (a < 0 || b < 0) return a < 0 ? b : a;
            while (a != b)
            {
                while (domDepth[a] > domDepth[b]) a = idom[a];
                while (domDepth[b] > domDepth[a]) b = idom[b];
                if (a == b) break;
                a = idom[a];
                b = idom[b];
            }
            return a;
        };

        // 判断指令 inst 的操作数是否都能在 target 块之前/之内使用。
        // 在 target 内定义的同一块操作数允许移动后放在它的定义之后。
        auto operandsDominate = [&](Instruction* inst, int target) -> bool {
            for (auto* op : getInstructionOperands(inst))
            {
                if (!op || op->getType() != OperandType::REG) continue;
                auto it = defBlock.find(op);
                if (it == defBlock.end()) continue;  // 函数参数等
                if (static_cast<int>(it->second) == target)
                    continue;  // 在 LCA 内定义，移动后放在该定义之后即可
                if (!dominates(static_cast<int>(it->second), target)) return false;
            }
            return true;
        };

        // 第四步：按表达式 key 分组，找出可以合并/提升的重复表达式。
        std::map<std::string, std::vector<Instruction*>> groups;
        for (auto& [blockId, block] : function.blocks)
        {
            (void)blockId;
            for (auto* inst : block->insts)
            {
                if (!safeToHoist(inst)) continue;
                if (!resultOf(inst)) continue;
                groups[makeExprKey(inst)].push_back(inst);
            }
        }
        std::set<Instruction*> deadGcm;

        for (auto& [key, insts] : groups)
        {
            (void)key;
            // 至少两份相同表达式才需要合并。
            if (insts.size() < 2) continue;

            // 计算所有定义块的最近公共支配块 LCA。
            int l = static_cast<int>(blockOf[insts[0]]);
            for (size_t i = 1; i < insts.size(); ++i)
                l = lca(l, static_cast<int>(blockOf[insts[i]]));

            Instruction* candidate = nullptr;

            // 优先选已经在 LCA 里的那一份，避免无意义的代码移动。
            for (auto* inst : insts)
            {
                if (static_cast<int>(blockOf[inst]) == l && operandsDominate(inst, l))
                {
                    candidate = inst;
                    break;
                }
            }

            // 否则选一个操作数都在 LCA 之前定义的，作为移动候选。
            if (!candidate)
            {
                for (auto* inst : insts)
                {
                    if (operandsDominate(inst, l))
                    {
                        candidate = inst;
                        break;
                    }
                }
            }

            if (!candidate) continue;

            // 如果候选不在 LCA，移动到 LCA 的 phi 之后，
            // 并保证在 LCA 内操作数定义之后插入。
            if (static_cast<int>(blockOf[candidate]) != l)
            {
                Block* srcBlock = cfg->id2block[blockOf[candidate]];
                auto   sit      = std::find(srcBlock->insts.begin(), srcBlock->insts.end(), candidate);
                if (sit == srcBlock->insts.end()) continue;
                srcBlock->insts.erase(sit);

                Block* dstBlock = cfg->id2block[static_cast<size_t>(l)];
                auto&  dstInsts = dstBlock->insts;

                size_t insertIdx = 0;
                while (insertIdx < dstInsts.size() && dstInsts[insertIdx]->opcode == Operator::PHI) ++insertIdx;

                for (auto* op : getInstructionOperands(candidate))
                {
                    if (!op || op->getType() != OperandType::REG) continue;
                    auto dit = defInst.find(op);
                    if (dit == defInst.end()) continue;
                    if (static_cast<int>(blockOf[dit->second]) != l) continue;
                    for (size_t i = 0; i < dstInsts.size(); ++i)
                    {
                        if (dstInsts[i] == dit->second)
                        {
                            insertIdx = std::max(insertIdx, i + 1);
                            break;
                        }
                    }
                }

                dstInsts.insert(dstInsts.begin() + static_cast<long>(insertIdx), candidate);

                blockOf[candidate] = static_cast<size_t>(l);
                if (auto* res = resultOf(candidate)) defBlock[res] = static_cast<size_t>(l);
            }

            // 用候选值替换其他分支中的相同表达式结果，并删除重复指令。
            Operand* targetVal = resultOf(candidate);
            for (auto* inst : insts)
            {
                if (inst == candidate) continue;
                if (auto* res = resultOf(inst))
                {
                    replaceAllUses(function, res, targetVal);
                    deadGcm.insert(inst);
                }
            }
        }

        eraseInstructions(function, deadGcm);
        }  // gcmIter
    }
}  // namespace ME
