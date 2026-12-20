#include <middleend/pass/gvn_gcm.h>

#include <middleend/pass/analysis/analysis_manager.h>
#include <middleend/pass/analysis/cfg.h>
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

        std::string opKey(Operand* op) { return op ? op->toString() : "null"; }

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

        bool safeToHoist(Instruction* inst)
        {
            if (!isPureScalar(inst)) return false;
            if (inst->opcode == Operator::DIV || inst->opcode == Operator::MOD) return false;
            return true;
        }
    }  // namespace

    void GVNGCMpass::runOnFunction(Function& function)
    {
        auto* cfg = Analysis::AM.get<Analysis::CFG>(function);
        const size_t n = cfg->G_id.size();
        if (n == 0) return;

        // ---------- RPO（逆后序） ----------
        std::vector<int> postorder;
        std::vector<int> state(n, 0);
        std::vector<size_t> nextEdge(n, 0);
        std::vector<int> stack;
        stack.push_back(0);
        state[0] = 1;

        while (!stack.empty())
        {
            int u = stack.back();
            if (nextEdge[u] < cfg->G_id[u].size())
            {
                int v = cfg->G_id[u][nextEdge[u]++];
                if (v < 0 || static_cast<size_t>(v) >= n) continue;
                if (!cfg->id2block.count(static_cast<size_t>(v))) continue;
                if (state[v] == 0)
                {
                    state[v] = 1;
                    stack.push_back(v);
                }
            }
            else
            {
                state[u] = 2;
                postorder.push_back(u);
                stack.pop_back();
            }
        }

        std::vector<int> rpo(postorder.rbegin(), postorder.rend());
        std::vector<int> rpoNum(n, -1);
        for (size_t i = 0; i < rpo.size(); ++i) rpoNum[rpo[i]] = static_cast<int>(i);

        // ---------- Cooper 迭代求直接支配者 ----------
        std::vector<int> idom(n, -1);
        if (n > 0) idom[0] = 0;

        auto intersect = [&](int a, int b) {
            while (a != b)
            {
                while (rpoNum[a] > rpoNum[b]) a = idom[a];
                while (rpoNum[b] > rpoNum[a]) b = idom[b];
            }
            return a;
        };

        bool changed = true;
        while (changed)
        {
            changed = false;
            for (size_t i = 1; i < rpo.size(); ++i)
            {
                int b = rpo[i];
                int newIdom = -1;
                for (int p : cfg->invG_id[b])
                {
                    if (p < 0 || static_cast<size_t>(p) >= n) continue;
                    if (idom[p] == -1) continue;
                    if (newIdom == -1)
                        newIdom = p;
                    else
                        newIdom = intersect(p, newIdom);
                }
                if (newIdom != -1 && idom[b] != newIdom)
                {
                    idom[b] = newIdom;
                    changed = true;
                }
            }
        }

        std::vector<std::vector<int>> domChildren(n);
        for (size_t i = 1; i < rpo.size(); ++i)
        {
            int b = rpo[i];
            if (idom[b] >= 0 && idom[b] != b) domChildren[idom[b]].push_back(b);
        }

        auto dominates = [&](int a, int b) -> bool {
            if (a < 0 || b < 0) return false;
            while (b != -1)
            {
                if (b == a) return true;
                if (b == 0) break;
                b = idom[b];
            }
            return false;
        };

        // ---------- 1. 支配树作用域内的 GVN ----------
        std::map<std::string, Operand*> table;
        std::vector<std::string>        undo;
        std::set<Instruction*>          dead;

        // 迭代版支配树 DFS，避免深递归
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
                auto& children = domChildren[id];
                for (auto it = children.rbegin(); it != children.rend(); ++it)
                    st.push_back({*it, 0});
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

        auto lca = [&](int a, int b) {
            if (a < 0 || b < 0) return a < 0 ? b : a;
            while (a != b)
            {
                while (rpoNum[a] > rpoNum[b]) a = idom[a];
                while (rpoNum[b] > rpoNum[a]) b = idom[b];
            }
            return a;
        };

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
            if (insts.size() < 2) continue;

            int l = static_cast<int>(blockOf[insts[0]]);
            for (size_t i = 1; i < insts.size(); ++i)
                l = lca(l, static_cast<int>(blockOf[insts[i]]));

            Instruction* candidate = nullptr;

            // 优先选已经在 LCA 里的那一份
            for (auto* inst : insts)
            {
                if (static_cast<int>(blockOf[inst]) == l && operandsDominate(inst, l))
                {
                    candidate = inst;
                    break;
                }
            }

            // 否则选一个操作数都在 LCA 之前定义的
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

            // 如果候选不在 LCA，移动到 LCA 的 phi 之后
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
