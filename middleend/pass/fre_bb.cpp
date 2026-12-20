#include <middleend/pass/fre_bb.h>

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
                    auto*    arith = static_cast<ArithmeticInst*>(inst);
                    std::string a = opKey(arith->lhs);
                    std::string b = opKey(arith->rhs);
                    bool commutative = inst->opcode == Operator::ADD || inst->opcode == Operator::MUL ||
                                       inst->opcode == Operator::FADD || inst->opcode == Operator::FMUL ||
                                       inst->opcode == Operator::BITAND || inst->opcode == Operator::BITXOR;
                    if (commutative && a > b) std::swap(a, b);
                    key += std::to_string(static_cast<int>(arith->dt)) + ":" + a + "," + b;
                    break;
                }
                case Operator::ICMP:
                {
                    auto* cmp = static_cast<IcmpInst*>(inst);
                    std::string a = opKey(cmp->lhs);
                    std::string b = opKey(cmp->rhs);
                    bool commutative = cmp->cond == ICmpOp::EQ || cmp->cond == ICmpOp::NE;
                    if (commutative && a > b) std::swap(a, b);
                    key += std::to_string(static_cast<int>(cmp->dt)) + ":" +
                           std::to_string(static_cast<int>(cmp->cond)) + ":" + a + "," + b;
                    break;
                }
                case Operator::FCMP:
                {
                    auto* cmp = static_cast<FcmpInst*>(inst);
                    std::string a = opKey(cmp->lhs);
                    std::string b = opKey(cmp->rhs);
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

        bool isPureExpr(Instruction* inst)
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
    }  // namespace

    void FREBasicBlockPass::runOnFunction(Function& function)
    {
        // 指令结果 -> 定义指令，用于追溯 GEP 的基址
        std::map<Operand*, Instruction*> defs;
        for (auto& [blockId, block] : function.blocks)
        {
            (void)blockId;
            for (auto* inst : block->insts)
                if (auto* res = resultOf(inst)) defs[res] = inst;
        }

        std::function<Operand*(Operand*)> rootOf;
        rootOf = [&](Operand* op) -> Operand* {
            if (!op) return op;
            auto it = defs.find(op);
            if (it == defs.end()) return op;
            if (it->second->opcode == Operator::GETELEMENTPTR)
                return rootOf(static_cast<GEPInst*>(it->second)->basePtr);
            return op;
        };

        auto isBase = [&](Operand* op) -> bool {
            if (!op) return false;
            if (op->getType() == OperandType::GLOBAL) return true;
            auto it = defs.find(op);
            return it != defs.end() && it->second->opcode == Operator::ALLOCA;
        };

        auto mayAlias = [&](Operand* a, Operand* b) -> bool {
            if (!a || !b) return true;
            if (a == b) return true;
            Operand* ra = rootOf(a);
            Operand* rb = rootOf(b);
            if (ra == rb) return true;  // 同一数组/同一基址，保守认为可能别名
            if (isBase(ra) && isBase(rb)) return false;
            if (ra->getType() == OperandType::GLOBAL && rb->getType() == OperandType::GLOBAL) return false;
            return true;
        };

        std::set<Instruction*> dead;

        for (auto& [blockId, block] : function.blocks)
        {
            (void)blockId;

            std::map<std::string, Operand*> exprTable;
            // ptr -> (type, value)
            std::map<Operand*, std::pair<DataType, Operand*>> loadTable;

            for (auto* inst : block->insts)
            {
                if (inst->opcode == Operator::CALL)
                {
                    // 调用可能读写任意内存
                    loadTable.clear();
                    continue;
                }

                if (inst->opcode == Operator::STORE)
                {
                    auto* store = static_cast<StoreInst*>(inst);

                    auto existing = loadTable.find(store->ptr);
                    if (existing != loadTable.end() && existing->second.first == store->dt &&
                        existing->second.second == store->val)
                    {
                        // 同一地址已经确定是这个值，重复 store 可删
                        dead.insert(store);
                        continue;
                    }

                    for (auto it = loadTable.begin(); it != loadTable.end();)
                    {
                        if (mayAlias(it->first, store->ptr))
                            it = loadTable.erase(it);
                        else
                            ++it;
                    }
                    loadTable[store->ptr] = {store->dt, store->val};
                    continue;
                }

                if (inst->opcode == Operator::LOAD)
                {
                    auto* load = static_cast<LoadInst*>(inst);
                    auto  it    = loadTable.find(load->ptr);
                    if (it != loadTable.end() && it->second.first == load->dt)
                    {
                        replaceAllUses(function, load->res, it->second.second);
                        dead.insert(load);
                        continue;
                    }
                    loadTable[load->ptr] = {load->dt, load->res};
                    continue;
                }

                if (!isPureExpr(inst)) continue;

                Operand* res = resultOf(inst);
                if (!res) continue;

                std::string key = makeExprKey(inst);
                auto        it  = exprTable.find(key);
                if (it != exprTable.end())
                {
                    replaceAllUses(function, res, it->second);
                    dead.insert(inst);
                }
                else
                {
                    exprTable[key] = res;
                }
            }
        }

        eraseInstructions(function, dead);
    }
}  // namespace ME
