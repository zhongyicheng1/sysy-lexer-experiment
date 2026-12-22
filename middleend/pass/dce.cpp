#include <middleend/pass/dce.h>
#include <middleend/pass/analysis/analysis_manager.h>
#include <middleend/module/ir_block.h>
#include <middleend/module/ir_function.h>
#include <middleend/module/ir_instruction.h>

#include <unordered_map>
#include <unordered_set>

namespace ME
{
    void DCEPass::runOnFunction(Function& function)
    {
        // 本阶段只处理 dims 为空的标量 alloca。
        std::unordered_map<Operand*, AllocaInst*> scalarAllocas;

        for (auto& [blockId, block] : function.blocks)
        {
            if (!block) continue;
            for (Instruction* inst : block->insts)
            {
                if (!inst || inst->opcode != Operator::ALLOCA) continue;

                auto* alloca = static_cast<AllocaInst*>(inst);
                if (alloca->dims.empty() && alloca->res) scalarAllocas[alloca->res] = alloca;
            }
        }

        if (scalarAllocas.empty()) return;

        // 收集真正被 load 读取的标量 alloca。
        std::unordered_set<Operand*> loadedAllocas;

        for (auto& [blockId, block] : function.blocks)
        {
            if (!block) continue;
            for (Instruction* inst : block->insts)
            {
                if (!inst || inst->opcode != Operator::LOAD) continue;

                auto* load = static_cast<LoadInst*>(inst);
                if (scalarAllocas.find(load->ptr) != scalarAllocas.end()) loadedAllocas.insert(load->ptr);
            }
        }

        // 完全没有 load 的标量 alloca 连同所有以它为目标的 store 一起删除。
        std::unordered_set<Operand*> deadAllocas;

        for (auto& [result, alloca] : scalarAllocas)
        {
            (void)alloca;
            if (loadedAllocas.find(result) == loadedAllocas.end()) deadAllocas.insert(result);
        }

        if (deadAllocas.empty()) return;

        bool changed = false;

        for (auto& [blockId, block] : function.blocks)
        {
            if (!block) continue;

            auto it = block->insts.begin();
            while (it != block->insts.end())
            {
                Instruction* inst   = *it;
                bool         remove = false;

                if (inst)
                {
                    if (inst->opcode == Operator::STORE)
                    {
                        auto* store = static_cast<StoreInst*>(inst);
                        remove      = deadAllocas.find(store->ptr) != deadAllocas.end();
                    }
                    else if (inst->opcode == Operator::ALLOCA)
                    {
                        auto* alloca = static_cast<AllocaInst*>(inst);
                        remove       = deadAllocas.find(alloca->res) != deadAllocas.end();
                    }
                }

                if (remove)
                {
                    it = block->insts.erase(it);
                    delete inst;
                    changed = true;
                }
                else
                {
                    ++it;
                }
            }
        }

        if (changed) Analysis::AM.invalidate(function);
    }

}  // namespace ME
