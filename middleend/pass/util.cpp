#include <middleend/pass/util.h>
#include <middleend/module/ir_block.h>
#include <middleend/module/ir_function.h>
#include <middleend/module/ir_instruction.h>

namespace ME
{
    namespace
    {
        void replaceInstructionUses(
            Instruction* instruction, const std::unordered_map<Operand*, Operand*>& replacements)
        {
            auto replace = [&](Operand*& operand) {
                if (!operand) return;

                auto it = replacements.find(operand);
                if (it != replacements.end()) operand = it->second;
            };

            // 这里只替换 SSA 值操作数。BrCond/BrUncond 的目标标签和 Phi 的 incoming
            // 标签属于控制流标签，不是 SSA 值使用，本函数不改写它们。
            if (auto* inst = dynamic_cast<ArithmeticInst*>(instruction))
            {
                replace(inst->lhs);
                replace(inst->rhs);
            }
            else if (auto* inst = dynamic_cast<IcmpInst*>(instruction))
            {
                replace(inst->lhs);
                replace(inst->rhs);
            }
            else if (auto* inst = dynamic_cast<FcmpInst*>(instruction))
            {
                replace(inst->lhs);
                replace(inst->rhs);
            }
            else if (auto* inst = dynamic_cast<LoadInst*>(instruction))
            {
                replace(inst->ptr);
            }
            else if (auto* inst = dynamic_cast<StoreInst*>(instruction))
            {
                replace(inst->ptr);
                replace(inst->val);
            }
            else if (auto* inst = dynamic_cast<GEPInst*>(instruction))
            {
                replace(inst->basePtr);
                for (Operand*& index : inst->idxs) replace(index);
            }
            else if (auto* inst = dynamic_cast<CallInst*>(instruction))
            {
                for (auto& arg : inst->args) replace(arg.second);
            }
            else if (auto* inst = dynamic_cast<RetInst*>(instruction))
            {
                replace(inst->res);
            }
            else if (auto* inst = dynamic_cast<BrCondInst*>(instruction))
            {
                replace(inst->cond);
            }
            else if (auto* inst = dynamic_cast<PhiInst*>(instruction))
            {
                for (auto& entry : inst->incomingVals) replace(entry.second);
            }
            else if (auto* inst = dynamic_cast<SI2FPInst*>(instruction))
            {
                replace(inst->src);
            }
            else if (auto* inst = dynamic_cast<FP2SIInst*>(instruction))
            {
                replace(inst->src);
            }
            else if (auto* inst = dynamic_cast<ZextInst*>(instruction))
            {
                replace(inst->src);
            }
        }
    }  // namespace

    void replaceAllUsesInFunction(
        Function& function, const std::unordered_map<Operand*, Operand*>& replacements)
    {
        if (replacements.empty()) return;

        for (auto& [blockId, block] : function.blocks)
        {
            if (!block) continue;

            for (Instruction* instruction : block->insts)
            {
                if (!instruction) continue;
                replaceInstructionUses(instruction, replacements);
            }
        }
    }

    void replaceAllUsesInFunction(Function& function, Operand* oldValue, Operand* newValue)
    {
        if (!oldValue || oldValue == newValue) return;

        std::unordered_map<Operand*, Operand*> replacements;
        replacements.emplace(oldValue, newValue);
        replaceAllUsesInFunction(function, replacements);
    }

}  // namespace ME
