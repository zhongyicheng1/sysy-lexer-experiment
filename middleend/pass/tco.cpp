#include <middleend/pass/tco.h>

#include <middleend/module/ir_function.h>
#include <middleend/module/ir_block.h>
#include <middleend/module/ir_instruction.h>
#include <middleend/module/ir_operand.h>
#include <middleend/pass/analysis/analysis_manager.h>
#include <middleend/pass/util/use_def.h>

#include <algorithm>
#include <deque>
#include <map>
#include <set>
#include <vector>

namespace ME
{
    namespace
    {
        // 目的：判断一个操作数是不是指定 blockId 对应的标签。
        // 用于检查“块是否跳到入口块”“phi 的 incoming 是否来自入口块”。
        bool isLabelId(Operand* op, size_t id)
        {
            return op && op->getType() == OperandType::LABEL &&
                   static_cast<LabelOperand*>(op)->lnum == id;
        }

        // 目的：判断一个块的 terminator 是否可能跳到指定块 id。
        // 只看最后一条终结指令：无条件 br 看 target，条件 br 看 true/false 两个目标。
        bool blockBranchesTo(const Block* block, size_t id)
        {
            if (!block || block->insts.empty()) return false;
            auto* term = block->insts.back();
            if (term->opcode == Operator::BR_UNCOND)
                return isLabelId(static_cast<BrUncondInst*>(term)->target, id);
            if (term->opcode == Operator::BR_COND)
            {
                auto* br = static_cast<BrCondInst*>(term);
                return isLabelId(br->trueTar, id) || isLabelId(br->falseTar, id);
            }
            return false;
        }
    }  // namespace

    // 目的：把自递归的尾调用改写成循环。
    // 流程：
    //   1. 检查入口块形态，并找到每个形参对应的 alloca；
    //   2. 找出“调用自身 + 紧跟 ret”且结果只被 ret 使用的调用；
    //   3. 入口块保留 alloca 和形参初始化，函数主体移到新的循环头；
    //   4. 每个尾调用改成“把新实参写回形参 alloca，再跳回循环头”。
    // 注意：本 Pass 应在 UnifyReturn 之前运行，否则多个 ret 会被合并成 phi，
    //       尾调用后紧跟 ret 的形状就不存在了。
    void TCOPass::runOnFunction(Function& function)
    {
        if (!function.funcDef || function.funcDef->argRegs.empty()) return;

        auto entryIt = function.blocks.find(0);
        if (entryIt == function.blocks.end()) return;
        Block* entry = entryIt->second;

        const std::string& selfName = function.funcDef->funcName;

        // 入口块如果有其他块跳入，不能直接改成 preheader
        for (auto& [id, block] : function.blocks)
            if (id != 0 && blockBranchesTo(block, 0)) return;

        // 入口块若出现在 phi 的 incoming 中，保守跳过
        for (auto& [id, block] : function.blocks)
        {
            (void)id;
            for (auto* inst : block->insts)
            {
                if (inst->opcode != Operator::PHI) continue;
                auto* phi = static_cast<PhiInst*>(inst);
                for (auto& [label, value] : phi->incomingVals)
                {
                    (void)value;
                    if (isLabelId(label, 0)) return;
                }
            }
        }

        // 找每个形参对应的 alloca：入口块中 store <argReg>, <allocaPtr>。
        // allocaByRes 先建立“alloca 结果 -> alloca 指令”，再从 store 反查。
        std::map<Operand*, AllocaInst*> allocaByRes;
        for (auto* inst : entry->insts)
            if (inst->opcode == Operator::ALLOCA)
            {
                auto* a          = static_cast<AllocaInst*>(inst);
                allocaByRes[a->res] = a;
            }

        std::vector<AllocaInst*> paramAllocas(function.funcDef->argRegs.size(), nullptr);
        for (auto* inst : entry->insts)
        {
            if (inst->opcode != Operator::STORE) continue;
            auto* store = static_cast<StoreInst*>(inst);
            for (size_t i = 0; i < function.funcDef->argRegs.size(); ++i)
            {
                Operand* argReg = function.funcDef->argRegs[i].second;
                if (store->val == argReg)
                {
                    auto it = allocaByRes.find(store->ptr);
                    if (it != allocaByRes.end()) paramAllocas[i] = it->second;
                }
            }
        }

        for (auto* a : paramAllocas)
            if (!a) return;  // 形参没有落地 alloca（可能已 mem2reg），不处理

        // 找尾调用：自递归调用，且紧接着就是 ret，ret 值就是调用结果。
        // buildUseMap 用来确认调用结果只被这个 ret 使用，避免误改非尾调用。
        UseMap uses;
        buildUseMap(function, uses);

        std::set<Instruction*> tailCalls;
        for (auto& [id, block] : function.blocks)
        {
            (void)id;
            for (size_t i = 0; i < block->insts.size(); ++i)
            {
                auto* inst = block->insts[i];
                if (inst->opcode != Operator::CALL) continue;
                auto* call = static_cast<CallInst*>(inst);
                if (call->funcName != selfName) continue;

                if (i + 1 >= block->insts.size()) continue;
                auto* ret = block->insts[i + 1];
                if (ret->opcode != Operator::RET) continue;
                auto* retInst = static_cast<RetInst*>(ret);
                if (retInst->res != call->res) continue;

                if (call->res)
                {
                    auto it = uses.find(call->res);
                    if (it == uses.end() || it->second.size() != 1) continue;
                }

                tailCalls.insert(call);
            }
        }

        if (tailCalls.empty()) return;

        // 入口块保留：alloca、参数初始化 store；其余（函数体）移到新的循环头。
        // 新循环头就是“下一次递归调用”要重新执行的函数体入口。
        Block* header = function.createBlock();

        std::deque<Instruction*> entryKept;
        std::deque<Instruction*> bodyMoved;

        for (auto* inst : entry->insts)
        {
            bool keep = false;
            if (inst->opcode == Operator::ALLOCA)
                keep = true;
            else if (inst->opcode == Operator::STORE)
            {
                auto* store = static_cast<StoreInst*>(inst);
                for (size_t i = 0; i < function.funcDef->argRegs.size(); ++i)
                {
                    if (store->val == function.funcDef->argRegs[i].second &&
                        store->ptr == paramAllocas[i]->res)
                    {
                        keep = true;
                        break;
                    }
                }
            }

            if (keep)
                entryKept.push_back(inst);
            else
                bodyMoved.push_back(inst);
        }

        entry->insts.swap(entryKept);
        header->insts.swap(bodyMoved);

        // 入口块无条件进入循环头
        entry->insts.push_back(new BrUncondInst(getLabelOperand(header->blockId)));

        // 改写每个尾调用：把实参写回形参 alloca，再跳回循环头。
        // 这样不再产生新的函数调用栈帧，而是复用当前栈帧的变量。
        for (auto& [id, block] : function.blocks)
        {
            (void)id;

            std::deque<Instruction*> rebuilt;
            bool                     changed = false;

            for (size_t i = 0; i < block->insts.size(); ++i)
            {
                Instruction* inst = block->insts[i];

                if (!tailCalls.count(inst))
                {
                    rebuilt.push_back(inst);
                    continue;
                }

                auto* call = static_cast<CallInst*>(inst);
                if (i + 1 >= block->insts.size()) return;

                Instruction* next = block->insts[i + 1];
                if (next->opcode != Operator::RET) return;

                for (size_t argIndex = 0; argIndex < call->args.size(); ++argIndex)
                {
                    if (argIndex >= paramAllocas.size()) break;
                    AllocaInst* alloca = paramAllocas[argIndex];
                    StoreInst*  store  = new StoreInst(alloca->dt, call->args[argIndex].second, alloca->res);
                    rebuilt.push_back(store);
                }

                rebuilt.push_back(new BrUncondInst(getLabelOperand(header->blockId)));

                delete call;
                delete next;
                changed = true;
                break;  // 调用后紧跟 ret，块到此结束
            }

            if (changed)
            {
                block->insts.swap(rebuilt);
            }
        }

        Analysis::AM.invalidate(function);
    }
}  // namespace ME
