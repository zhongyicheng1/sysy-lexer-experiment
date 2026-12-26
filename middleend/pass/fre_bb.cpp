#include <middleend/pass/fre_bb.h>

#include <middleend/pass/util/use_def.h>
#include <middleend/pass/util.h>
#include <middleend/module/ir_function.h>
#include <middleend/module/ir_module.h>
#include <middleend/module/ir_block.h>
#include <middleend/module/ir_instruction.h>
#include <middleend/module/ir_operand.h>

#include <algorithm>
#include <deque>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace ME
{
    namespace
    {
        // 目的：取出指令定义的结果操作数。
        // 不是所有指令都有结果，例如 store/br/ret 返回 nullptr。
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

        // 目的：把操作数转成稳定的字符串，作为表达式表的 key 的一部分。
        std::string opKey(Operand* op) { return op ? op->toString() : "null"; }

        // 目的：为一条纯表达式生成规范化 key。
        // key 包含 opcode、操作数；交换律运算会把两个操作数排序，
        // 这样 a+b 和 b+a 能命中同一个表达式表项。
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

        // 目的：判断一条指令是否是无内存副作用的纯标量表达式，
        // 只有纯表达式才适合放进表达式表。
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

    // 目的：在整个模块上做保守的函数纯度分析，再逐函数执行块内 FRE。
    // 纯度判定非常保守：函数内只要出现 STORE 或调用未知/impure 函数，
    // 就认为它不纯；外部函数（getint/putint 等）不在 module.functions 中，
    // 因此调用它们也会被视为 impure。
    // 这样纯函数调用可以参与 CSE，而 impure call 仍清空内存表。
    void FREBasicBlockPass::runOnModule(Module& module)
    {
        std::unordered_map<std::string, bool> pure;

        // 初始假设所有有定义的函数都是纯函数，后面按指令逐步排除。
        for (auto* function : module.functions)
        {
            if (function && function->funcDef)
                pure[function->funcDef->funcName] = true;
        }

        bool changed = true;
        while (changed)
        {
            changed = false;

            for (auto* function : module.functions)
            {
                if (!function || !function->funcDef) continue;

                const std::string& name = function->funcDef->funcName;
                auto& state = pure[name];
                if (!state) continue;

                bool ok = true;

                for (auto& [blockId, block] : function->blocks)
                {
                    if (!block) continue;

                    for (Instruction* inst : block->insts)
                    {
                        if (!inst) continue;

                        // 任何显式写内存都保守认为有副作用。
                        if (inst->opcode == Operator::STORE)
                        {
                            ok = false;
                            break;
                        }

                        // 调用必须指向一个已知且仍然为纯的函数；
                        // 外部函数或 impure 函数都会使当前函数不纯。
                        if (inst->opcode == Operator::CALL)
                        {
                            auto* call = static_cast<CallInst*>(inst);
                            auto it = pure.find(call->funcName);
                            if (it == pure.end() || !it->second)
                            {
                                ok = false;
                                break;
                            }
                        }
                    }

                    if (!ok) break;
                }

                if (!ok)
                {
                    state = false;
                    changed = true;
                }
            }
        }

        pureFunctions.clear();
        for (auto& [name, isPure] : pure)
        {
            if (isPure) pureFunctions.insert(name);
        }

        for (auto* function : module.functions)
        {
            if (function) runOnFunction(*function);
        }
    }

    // 目的：在单个基本块内消除重复表达式、重复 load 和重复 store。
    // 流程：
    //   1. 建立结果 -> 定义指令的表，并实现 GEP 基址追溯和 mayAlias；
    //   2. 每个基本块内部维护 exprTable（表达式 -> 值）和 loadTable（地址 -> 值）；
    //   3. call 保守清空 loadTable；store 更新/失效 loadTable 并删除重复 store；
    //   4. 重复表达式和重复 load 直接复用已有结果，并把被替代的指令标记删除。
    // 注意：本 Pass 只做块内优化；跨基本块的 GVN/GCM 由 GVN/GCM Pass 处理。
    void FREBasicBlockPass::runOnFunction(Function& function)
    {
        // 第一步：结果 -> 定义指令，用于追溯 GEP 的基址和判断别名。
        std::map<Operand*, Instruction*> defs;
        for (auto& [blockId, block] : function.blocks)
        {
            (void)blockId;
            for (auto* inst : block->insts)
                if (auto* res = resultOf(inst)) defs[res] = inst;
        }

        // 递归追溯 GEP 的 basePtr，得到指针所属的根地址。
        // 例如 gep(gep(a, i), j) 最终追溯到 a。
        std::function<Operand*(Operand*)> rootOf;
        rootOf = [&](Operand* op) -> Operand* {
            if (!op) return op;
            auto it = defs.find(op);
            if (it == defs.end()) return op;
            if (it->second->opcode == Operator::GETELEMENTPTR)
                return rootOf(static_cast<GEPInst*>(it->second)->basePtr);
            return op;
        };

        // 判断一个操作数是不是“内存根”：局部 alloca 或全局变量。
        auto isBase = [&](Operand* op) -> bool {
            if (!op) return false;
            if (op->getType() == OperandType::GLOBAL) return true;
            auto it = defs.find(op);
            return it != defs.end() && it->second->opcode == Operator::ALLOCA;
        };

        // 保守别名判断：不同 alloca/global 通常不别名；
        // 同一数组的不同下标仍然认为可能别名。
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

        // 记录结果替换关系，最后一次性应用。
        // 如果每个重复表达式都立刻 replaceAllUses，会在大型函数上退化为
        // “重复次数 × 全函数指令数”的扫描，noloadstore 上会非常慢。
        std::unordered_map<Operand*, Operand*> replacements;

        for (auto& [blockId, block] : function.blocks)
        {
            (void)blockId;

            // 每个基本块独立的表达式表与内存表。
            std::map<std::string, Operand*> exprTable;
            // ptr -> (type, value)
            std::map<Operand*, std::pair<DataType, Operand*>> loadTable;
            // 纯函数调用 key -> 已有调用结果。
            std::map<std::string, Operand*> callTable;

            for (auto* inst : block->insts)
            {
                // 纯函数调用不修改内存，可以参与调用 CSE；
                // impure call 可能读写任意内存，保守清空内存/调用表。
                if (inst->opcode == Operator::CALL)
                {
                    auto* call = static_cast<CallInst*>(inst);

                    if (pureFunctions.find(call->funcName) != pureFunctions.end())
                    {
                        // 只对有返回值的纯调用做 CSE。
                        if (call->res)
                        {
                            std::string key =
                                "call|" + call->funcName + "|" +
                                std::to_string(static_cast<int>(call->retType));

                            for (auto& arg : call->args)
                            {
                                key += "|" + std::to_string(static_cast<int>(arg.first)) +
                                       ":" + opKey(arg.second);
                            }

                            auto it = callTable.find(key);
                            if (it != callTable.end())
                            {
                                replacements[call->res] = it->second;
                                dead.insert(call);
                            }
                            else
                            {
                                callTable[key] = call->res;
                            }
                        }
                        continue;
                    }

                    // impure call：可能读/写任意内存。
                    loadTable.clear();
                    callTable.clear();
                    continue;
                }

                if (inst->opcode == Operator::STORE)
                {
                    auto* store = static_cast<StoreInst*>(inst);

                    // 内存被修改后，纯函数调用的结果也可能依赖被修改的内存。
                    // 保守清空调用表，避免跨 store 复用函数调用结果。
                    callTable.clear();

                    // store 之后，其他别名的 load 都需要失效。
                    // 如果同一地址已经确定为同一个值，则本次 store 是重复写入。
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
                    // 地址表里已经有同类型值：直接用旧值替换 load。
                    if (it != loadTable.end() && it->second.first == load->dt)
                    {
                        replacements[load->res] = it->second.second;
                        dead.insert(load);
                        continue;
                    }
                    loadTable[load->ptr] = {load->dt, load->res};
                    continue;
                }

                if (!isPureExpr(inst)) continue;

                Operand* res = resultOf(inst);
                if (!res) continue;

                // 纯表达式查表：同一个 key 已经在当前块算过，就直接复用。
                std::string key = makeExprKey(inst);
                auto        it  = exprTable.find(key);
                if (it != exprTable.end())
                {
                    // 把当前结果的所有使用改到已有值，并删除当前指令。
                    replacements[res] = it->second;
                    dead.insert(inst);
                }
                else
                {
                    // 首次出现，记录表达式结果供后续指令复用。
                    exprTable[key] = res;
                }
            }
        }

        // 在所有块扫描完成后，一次性应用替换关系。
        // 先解析替换链，避免把旧结果替换成另一个同样会被删除的结果。
        std::unordered_map<Operand*, Operand*> finalReplacements;
        for (auto& [from, to] : replacements)
        {
            Operand* cur = to;
            std::unordered_set<Operand*> visited;
            bool cycle = false;

            while (cur)
            {
                auto it = replacements.find(cur);
                if (it == replacements.end()) break;
                if (!visited.insert(cur).second)
                {
                    cycle = true;
                    break;
                }
                cur = it->second;
            }

            if (!cycle && cur && cur != from)
                finalReplacements[from] = cur;
        }

        if (!finalReplacements.empty())
            replaceAllUsesInFunction(function, finalReplacements);

        // 统一删除被替换的 load、重复 store 和重复表达式。
        eraseInstructions(function, dead);
    }
}  // namespace ME
