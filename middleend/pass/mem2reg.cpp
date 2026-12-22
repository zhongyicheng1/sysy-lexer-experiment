#include <middleend/pass/mem2reg.h>
#include <middleend/pass/util.h>
#include <middleend/pass/analysis/analysis_manager.h>
#include <middleend/module/ir_block.h>
#include <middleend/module/ir_function.h>
#include <middleend/module/ir_instruction.h>

#include <unordered_map>
#include <unordered_set>

namespace ME
{
    namespace
    {
        struct AllocaAccessInfo
        {
            Block* accessBlock       = nullptr;
            bool   hasAccess         = false;
            bool   firstAccessIsStore = false;
            bool   multipleBlocks    = false;
            bool   promotable        = false;
        };

        // 沿着 load 结果到值的映射链一直走到最终值。
        Operand* resolveLoad(Operand* value, const std::unordered_map<Operand*, Operand*>& loadValues)
        {
            if (!value) return nullptr;

            auto it = loadValues.find(value);
            if (it == loadValues.end()) return value;

            std::unordered_set<Operand*> visiting;
            visiting.insert(value);
            value = it->second;

            while (value)
            {
                auto next = loadValues.find(value);
                if (next == loadValues.end()) return value;

                // 有效 SSA 不应该出现环；这里做一个保护，避免死循环。
                if (!visiting.insert(value).second) return value;
                value = next->second;
            }

            return nullptr;
        }
    }  // namespace

    void Mem2RegPass::runOnFunction(Function& function)
    {
        // 收集标量 alloca，并统计其 load/store 的位置。
        std::unordered_map<Operand*, AllocaAccessInfo> allocas;

        for (auto& [blockId, block] : function.blocks)
        {
            if (!block) continue;

            for (Instruction* instruction : block->insts)
            {
                if (!instruction || instruction->opcode != Operator::ALLOCA) continue;

                auto* alloca = static_cast<AllocaInst*>(instruction);
                if (alloca->dims.empty() && alloca->res) allocas.emplace(alloca->res, AllocaAccessInfo{});
            }
        }

        if (allocas.empty()) return;

        auto recordAccess = [&](Operand* pointer, Block* block, bool isStore) {
            auto it = allocas.find(pointer);
            if (it == allocas.end()) return;

            AllocaAccessInfo& info = it->second;
            if (!info.hasAccess)
            {
                info.hasAccess          = true;
                info.accessBlock        = block;
                info.firstAccessIsStore = isStore;
            }
            else if (info.accessBlock != block)
            {
                info.multipleBlocks = true;
            }
        };

        for (auto& [blockId, block] : function.blocks)
        {
            if (!block) continue;

            for (Instruction* instruction : block->insts)
            {
                if (!instruction) continue;

                if (instruction->opcode == Operator::LOAD)
                {
                    auto* load = static_cast<LoadInst*>(instruction);
                    recordAccess(load->ptr, block, false);
                }
                else if (instruction->opcode == Operator::STORE)
                {
                    auto* store = static_cast<StoreInst*>(instruction);
                    recordAccess(store->ptr, block, true);
                }
            }
        }

        bool hasPromotable = false;
        for (auto& [result, info] : allocas)
        {
            info.promotable = info.hasAccess && !info.multipleBlocks && info.firstAccessIsStore;
            hasPromotable   = hasPromotable || info.promotable;
        }

        if (!hasPromotable) return;

        std::unordered_map<Operand*, Operand*> currentValue;
        for (auto& [result, info] : allocas)
        {
            if (info.promotable) currentValue.emplace(result, nullptr);
        }

        // 块内传播：store 更新当前值，load 记录“load 结果 -> 当前值”。
        std::unordered_map<Operand*, Operand*> loadValues;

        for (auto& [blockId, block] : function.blocks)
        {
            if (!block) continue;

            for (Instruction* instruction : block->insts)
            {
                if (!instruction) continue;

                if (instruction->opcode == Operator::STORE)
                {
                    auto* store = static_cast<StoreInst*>(instruction);

                    auto infoIt = allocas.find(store->ptr);
                    if (infoIt == allocas.end() || !infoIt->second.promotable) continue;

                    currentValue[store->ptr] = resolveLoad(store->val, loadValues);
                }
                else if (instruction->opcode == Operator::LOAD)
                {
                    auto* load = static_cast<LoadInst*>(instruction);

                    auto infoIt = allocas.find(load->ptr);
                    if (infoIt == allocas.end() || !infoIt->second.promotable) continue;

                    auto valueIt = currentValue.find(load->ptr);
                    if (valueIt == currentValue.end() || !valueIt->second || !load->res) continue;

                    loadValues[load->res] = resolveLoad(valueIt->second, loadValues);
                }
            }
        }

        // 只有满足条件的 alloca 的所有 load 都被记录后，才可以安全删除它的 alloca。
        for (auto& [blockId, block] : function.blocks)
        {
            if (!block) continue;

            for (Instruction* instruction : block->insts)
            {
                if (!instruction || instruction->opcode != Operator::LOAD) continue;

                auto* load = static_cast<LoadInst*>(instruction);
                auto  infoIt = allocas.find(load->ptr);
                if (infoIt == allocas.end() || !infoIt->second.promotable) continue;

                if (loadValues.find(load->res) == loadValues.end()) return;
            }
        }

        // 在删除之前完成所有 load 结果的最终值解析。
        std::unordered_map<Operand*, Operand*> finalValues;

        for (auto& [loadResult, value] : loadValues)
        {
            Operand* resolved = resolveLoad(value, loadValues);
            if (loadValues.find(resolved) != loadValues.end()) return;

            finalValues[loadResult] = resolved;
        }

        bool changed = false;

        if (!finalValues.empty())
        {
            // 批量一次扫描完成所有 load 结果的使用替换。
            replaceAllUsesInFunction(function, finalValues);
            changed = true;
        }

        std::unordered_set<Operand*> promotedAllocas;
        for (auto& [result, info] : allocas)
        {
            if (info.promotable) promotedAllocas.insert(result);
        }

        // 先替换、后删除；删除 load、目标为该 alloca 的 store 和 alloca 本身。
        for (auto& [blockId, block] : function.blocks)
        {
            if (!block) continue;

            auto it = block->insts.begin();
            while (it != block->insts.end())
            {
                Instruction* instruction = *it;
                bool         remove       = false;

                if (instruction)
                {
                    if (instruction->opcode == Operator::LOAD)
                    {
                        auto* load = static_cast<LoadInst*>(instruction);
                        remove     = finalValues.find(load->res) != finalValues.end();
                    }
                    else if (instruction->opcode == Operator::STORE)
                    {
                        auto* store = static_cast<StoreInst*>(instruction);
                        remove      = promotedAllocas.find(store->ptr) != promotedAllocas.end();
                    }
                    else if (instruction->opcode == Operator::ALLOCA)
                    {
                        auto* alloca = static_cast<AllocaInst*>(instruction);
                        remove       = promotedAllocas.find(alloca->res) != promotedAllocas.end();
                    }
                }

                if (remove)
                {
                    it = block->insts.erase(it);
                    delete instruction;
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
