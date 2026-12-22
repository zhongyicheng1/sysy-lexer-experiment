#include <middleend/pass/mem2reg.h>
#include <middleend/pass/util.h>
#include <middleend/pass/analysis/analysis_manager.h>
#include <middleend/pass/analysis/cfg.h>
#include <middleend/module/ir_block.h>
#include <middleend/module/ir_function.h>
#include <middleend/module/ir_instruction.h>

#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace ME
{
    namespace
    {
        struct AllocaAccessInfo
        {
            Block* accessBlock        = nullptr;
            bool   hasAccess          = false;
            bool   firstAccessIsStore = false;
            bool   multipleBlocks     = false;
            bool   promotable         = false;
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

        // 标量 alloca 的地址只允许作为 load/store 的 ptr 出现；
        // 其余任何值使用都视为逃逸。
        void markEscapingAllocas(
            Function& function, const std::unordered_set<Operand*>& candidates, std::unordered_set<Operand*>& escaping)
        {
            if (candidates.empty()) return;

            auto mark = [&](Operand* operand) {
                if (operand && candidates.find(operand) != candidates.end()) escaping.insert(operand);
            };

            for (auto& [blockId, block] : function.blocks)
            {
                if (!block) continue;

                for (Instruction* instruction : block->insts)
                {
                    if (!instruction) continue;

                    if (dynamic_cast<LoadInst*>(instruction)) continue;

                    if (auto* store = dynamic_cast<StoreInst*>(instruction))
                    {
                        mark(store->val);
                        continue;
                    }

                    if (auto* arith = dynamic_cast<ArithmeticInst*>(instruction))
                    {
                        mark(arith->lhs);
                        mark(arith->rhs);
                        continue;
                    }

                    if (auto* icmp = dynamic_cast<IcmpInst*>(instruction))
                    {
                        mark(icmp->lhs);
                        mark(icmp->rhs);
                        continue;
                    }

                    if (auto* fcmp = dynamic_cast<FcmpInst*>(instruction))
                    {
                        mark(fcmp->lhs);
                        mark(fcmp->rhs);
                        continue;
                    }

                    if (auto* gep = dynamic_cast<GEPInst*>(instruction))
                    {
                        mark(gep->basePtr);
                        for (Operand* index : gep->idxs) mark(index);
                        continue;
                    }

                    if (auto* call = dynamic_cast<CallInst*>(instruction))
                    {
                        for (auto& arg : call->args) mark(arg.second);
                        continue;
                    }

                    if (auto* ret = dynamic_cast<RetInst*>(instruction))
                    {
                        mark(ret->res);
                        continue;
                    }

                    if (auto* br = dynamic_cast<BrCondInst*>(instruction))
                    {
                        mark(br->cond);
                        continue;
                    }

                    if (auto* phi = dynamic_cast<PhiInst*>(instruction))
                    {
                        for (auto& entry : phi->incomingVals) mark(entry.second);
                        continue;
                    }

                    if (auto* si2fp = dynamic_cast<SI2FPInst*>(instruction))
                    {
                        mark(si2fp->src);
                        continue;
                    }

                    if (auto* fp2si = dynamic_cast<FP2SIInst*>(instruction))
                    {
                        mark(fp2si->src);
                        continue;
                    }

                    if (auto* zext = dynamic_cast<ZextInst*>(instruction))
                    {
                        mark(zext->src);
                        continue;
                    }

                    // AllocaInst 的 res 是定义；BrUncondInst 的目标是 label，
                    // 都不是候选 alloca 结果的 SSA 值使用。
                }
            }
        }

        struct DominatorInfo
        {
            std::unordered_map<size_t, size_t>                 idom;
            std::unordered_map<size_t, std::vector<size_t>>    children;
            std::unordered_map<size_t, std::unordered_set<size_t>> frontier;

            bool strictlyDominates(size_t a, size_t b) const
            {
                if (a == b) return false;

                size_t cur = b;
                while (cur != 0)
                {
                    auto it = idom.find(cur);
                    if (it == idom.end()) return false;

                    cur = it->second;
                    if (cur == a) return true;
                }

                return a == 0;
            }
        };

        // DomInfo 的 DomAnalyzer 实现目前包含 TODO，不可直接调用；
        // 这里基于 CFG 的边自行计算 idom 与支配边界。
        DominatorInfo computeDominatorInfo(const Analysis::CFG& cfg)
        {
            DominatorInfo info;

            std::unordered_set<size_t> reachable;
            for (auto& [blockId, block] : cfg.id2block)
            {
                if (block) reachable.insert(blockId);
            }

            if (reachable.find(0) == reachable.end()) return info;

            // 前驱列表（去重）。
            std::unordered_map<size_t, std::vector<size_t>> predecessors;
            for (size_t blockId : reachable)
            {
                std::unordered_set<size_t> seen;
                for (size_t predecessor : cfg.invG_id[blockId])
                {
                    if (reachable.find(predecessor) == reachable.end()) continue;
                    if (seen.insert(predecessor).second) predecessors[blockId].push_back(predecessor);
                }
            }

            std::unordered_map<size_t, std::unordered_set<size_t>> dominators;
            for (size_t blockId : reachable)
            {
                if (blockId == 0)
                    dominators[blockId].insert(0);
                else
                    dominators[blockId] = reachable;
            }

            bool changed = true;
            while (changed)
            {
                changed = false;

                for (size_t blockId : reachable)
                {
                    if (blockId == 0) continue;

                    std::unordered_set<size_t> newDominators;
                    auto predIt = predecessors.find(blockId);
                    if (predIt == predecessors.end() || predIt->second.empty())
                    {
                        newDominators.insert(blockId);
                    }
                    else
                    {
                        newDominators = dominators[predIt->second.front()];
                        for (size_t i = 1; i < predIt->second.size(); ++i)
                        {
                            const auto& other = dominators[predIt->second[i]];
                            for (auto it = newDominators.begin(); it != newDominators.end();)
                            {
                                if (other.find(*it) == other.end())
                                    it = newDominators.erase(it);
                                else
                                    ++it;
                            }
                        }
                        newDominators.insert(blockId);
                    }

                    if (newDominators != dominators[blockId])
                    {
                        dominators[blockId].swap(newDominators);
                        changed = true;
                    }
                }
            }

            info.idom[0] = 0;
            for (size_t blockId : reachable)
            {
                if (blockId == 0) continue;

                size_t immediateDominator = 0;
                size_t bestSize           = 0;
                bool   found              = false;

                for (size_t candidate : dominators[blockId])
                {
                    if (candidate == blockId) continue;

                    size_t size = dominators[candidate].size();
                    if (!found || size > bestSize)
                    {
                        immediateDominator = candidate;
                        bestSize           = size;
                        found              = true;
                    }
                }

                info.idom[blockId] = found ? immediateDominator : 0;
            }

            for (size_t blockId : reachable)
            {
                if (blockId == 0) continue;
                info.children[info.idom[blockId]].push_back(blockId);
            }

            // 支配边界：对每个多前驱块 b，沿每个前驱的 idom 链走到 idom[b]。
            for (size_t blockId : reachable)
            {
                if (blockId == 0) continue;

                auto predIt = predecessors.find(blockId);
                if (predIt == predecessors.end() || predIt->second.size() < 2) continue;

                for (size_t predecessor : predIt->second)
                {
                    size_t runner = predecessor;
                    while (runner != info.idom[blockId])
                    {
                        info.frontier[runner].insert(blockId);

                        if (runner == 0) break;

                        auto runnerIt = info.idom.find(runner);
                        if (runnerIt == info.idom.end()) break;
                        runner = runnerIt->second;
                    }
                }
            }

            return info;
        }

        bool renameBlock(size_t blockId, const Analysis::CFG& cfg, const DominatorInfo& domInfo,
            const std::unordered_map<size_t, PhiInst*>& phiAt, Operand* allocaRes, std::vector<Operand*>& stack,
            std::unordered_map<Operand*, Operand*>& replacements)
        {
            auto blockIt = cfg.id2block.find(blockId);
            if (blockIt == cfg.id2block.end() || !blockIt->second) return false;

            Block* block          = blockIt->second;
            size_t pushed         = 0;

            auto phiIt = phiAt.find(blockId);
            if (phiIt != phiAt.end())
            {
                stack.push_back(phiIt->second->res);
                ++pushed;
            }

            for (Instruction* instruction : block->insts)
            {
                if (!instruction) continue;

                if (instruction->opcode == Operator::LOAD)
                {
                    auto* load = static_cast<LoadInst*>(instruction);
                    if (load->ptr != allocaRes) continue;

                    if (stack.empty() || !load->res) return false;
                    replacements[load->res] = resolveLoad(stack.back(), replacements);
                }
                else if (instruction->opcode == Operator::STORE)
                {
                    auto* store = static_cast<StoreInst*>(instruction);
                    if (store->ptr != allocaRes) continue;

                    if (!store->val) return false;
                    stack.push_back(resolveLoad(store->val, replacements));
                    ++pushed;
                }
            }

            if (blockId >= cfg.G_id.size()) return false;

            // 为后继块中的 phi 填入来自当前块的 incoming 值。
            std::unordered_set<size_t> seenSuccessors;
            for (size_t successorId : cfg.G_id[blockId])
            {
                if (!seenSuccessors.insert(successorId).second) continue;

                auto successorPhi = phiAt.find(successorId);
                if (successorPhi == phiAt.end()) continue;

                if (stack.empty()) return false;
                successorPhi->second->addIncoming(resolveLoad(stack.back(), replacements), getLabelOperand(blockId));
            }

            auto childrenIt = domInfo.children.find(blockId);
            if (childrenIt != domInfo.children.end())
            {
                for (size_t child : childrenIt->second)
                {
                    if (!renameBlock(
                            child, cfg, domInfo, phiAt, allocaRes, stack, replacements))
                        return false;
                }
            }

            for (size_t i = 0; i < pushed; ++i) stack.pop_back();
            return true;
        }

        bool promoteAllocaFull(Function& function, const Analysis::CFG& cfg, const DominatorInfo& domInfo,
            const std::unordered_set<size_t>& definitionBlocks, Operand* allocaRes, DataType dataType)
        {
            std::unordered_map<size_t, PhiInst*>            phiAt;
            std::vector<std::pair<size_t, PhiInst*>>        insertedPhis;
            std::unordered_set<size_t>                      hasPhi;
            std::vector<size_t>                             worklist(
                definitionBlocks.begin(), definitionBlocks.end());

            // Cytron 的 phi 插入：从每个定值块出发，在支配边界链上放置 phi。
            while (!worklist.empty())
            {
                size_t blockId = worklist.back();
                worklist.pop_back();

                auto frontierIt = domInfo.frontier.find(blockId);
                if (frontierIt == domInfo.frontier.end()) continue;

                for (size_t phiBlockId : frontierIt->second)
                {
                    if (!hasPhi.insert(phiBlockId).second) continue;

                    auto blockIt = cfg.id2block.find(phiBlockId);
                    if (blockIt == cfg.id2block.end() || !blockIt->second) continue;

                    Block* phiBlock = blockIt->second;
                    auto   insertIt = phiBlock->insts.begin();
                    while (insertIt != phiBlock->insts.end() && *insertIt &&
                           (*insertIt)->opcode == Operator::PHI)
                        ++insertIt;

                    auto* phi = new PhiInst(dataType, getRegOperand(function.getNewRegId()));
                    phiBlock->insts.insert(insertIt, phi);

                    phiAt[phiBlockId] = phi;
                    insertedPhis.push_back({phiBlockId, phi});

                    if (definitionBlocks.find(phiBlockId) == definitionBlocks.end())
                        worklist.push_back(phiBlockId);
                }
            }

            std::vector<Operand*>                          stack;
            std::unordered_map<Operand*, Operand*>         replacements;

            bool ok = renameBlock(0, cfg, domInfo, phiAt, allocaRes, stack, replacements);

            // 确保该 alloca 的每个 load 都被重命名覆盖。
            if (ok)
            {
                for (auto& [blockId, block] : function.blocks)
                {
                    if (!ok || !block) continue;

                    for (Instruction* instruction : block->insts)
                    {
                        if (!instruction || instruction->opcode != Operator::LOAD) continue;

                        auto* load = static_cast<LoadInst*>(instruction);
                        if (load->ptr != allocaRes) continue;

                        if (!load->res || replacements.find(load->res) == replacements.end())
                        {
                            ok = false;
                            break;
                        }
                    }
                }
            }

            // 再做一次最终解析，保证替换目标不是马上要删除的 load 结果。
            std::unordered_map<Operand*, Operand*> finalReplacements;
            if (ok)
            {
                for (auto& [loadResult, value] : replacements)
                {
                    Operand* resolved = resolveLoad(value, replacements);
                    if (!resolved || replacements.find(resolved) != replacements.end())
                    {
                        ok = false;
                        break;
                    }
                    finalReplacements[loadResult] = resolved;
                }
            }

            // 失败时撤销本次为该 alloca 插入的 phi，不改动其它指令。
            if (!ok)
            {
                for (auto& [blockId, phi] : insertedPhis)
                {
                    auto blockIt = cfg.id2block.find(blockId);
                    if (blockIt != cfg.id2block.end() && blockIt->second)
                    {
                        Block* block = blockIt->second;
                        for (auto instructionIt = block->insts.begin();
                             instructionIt != block->insts.end(); ++instructionIt)
                        {
                            if (*instructionIt == phi)
                            {
                                block->insts.erase(instructionIt);
                                break;
                            }
                        }
                    }
                    delete phi;
                }
                return false;
            }

            bool changed = false;

            if (!finalReplacements.empty())
            {
                replaceAllUsesInFunction(function, finalReplacements);
                changed = true;
            }

            // 删除该 alloca 的 load、目标为该 alloca 的 store 和 alloca 本身；phi 保留。
            for (auto& [blockId, block] : function.blocks)
            {
                if (!block) continue;

                auto instructionIt = block->insts.begin();
                while (instructionIt != block->insts.end())
                {
                    Instruction* instruction = *instructionIt;
                    bool         remove      = false;

                    if (instruction)
                    {
                        if (instruction->opcode == Operator::LOAD)
                        {
                            auto* load = static_cast<LoadInst*>(instruction);
                            remove     = load->ptr == allocaRes;
                        }
                        else if (instruction->opcode == Operator::STORE)
                        {
                            auto* store = static_cast<StoreInst*>(instruction);
                            remove      = store->ptr == allocaRes;
                        }
                        else if (instruction->opcode == Operator::ALLOCA)
                        {
                            auto* alloca = static_cast<AllocaInst*>(instruction);
                            remove       = alloca->res == allocaRes;
                        }
                    }

                    if (remove)
                    {
                        instructionIt = block->insts.erase(instructionIt);
                        delete instruction;
                        changed = true;
                    }
                    else
                    {
                        ++instructionIt;
                    }
                }
            }

            return changed;
        }

        // B2 的块内快速路径：只处理所有访问都在同一块、首次访问为 store 的标量 alloca。
        void runBlockLocalMem2Reg(Function& function)
        {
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

            std::unordered_set<Operand*> candidates;
            for (auto& [result, info] : allocas) candidates.insert(result);

            std::unordered_set<Operand*> escaping;
            markEscapingAllocas(function, candidates, escaping);
            for (auto* result : escaping) allocas.erase(result);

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

                    auto* load  = static_cast<LoadInst*>(instruction);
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

        // B3 的完整 mem2reg：处理跨块标量 alloca，使用支配边界、phi 插入和支配树重命名。
        void runFullMem2Reg(Function& function)
        {
            bool hasScalarAlloca = false;
            for (auto& [blockId, block] : function.blocks)
            {
                if (!block) continue;

                for (Instruction* instruction : block->insts)
                {
                    if (!instruction || instruction->opcode != Operator::ALLOCA) continue;
                    auto* alloca = static_cast<AllocaInst*>(instruction);
                    if (alloca->dims.empty() && alloca->res)
                    {
                        hasScalarAlloca = true;
                        break;
                    }
                }
                if (hasScalarAlloca) break;
            }

            if (!hasScalarAlloca) return;

            const size_t blocksBefore = function.blocks.size();
            auto*        cfg          = Analysis::AM.get<Analysis::CFG>(function);
            bool         changed      = function.blocks.size() != blocksBefore;

            if (cfg->id2block.find(0) == cfg->id2block.end())
            {
                if (changed) Analysis::AM.invalidate(function);
                return;
            }

            std::unordered_map<Operand*, AllocaInst*> scalarAllocas;
            for (auto& [blockId, block] : cfg->id2block)
            {
                if (!block) continue;

                for (Instruction* instruction : block->insts)
                {
                    if (!instruction || instruction->opcode != Operator::ALLOCA) continue;

                    auto* alloca = static_cast<AllocaInst*>(instruction);
                    if (alloca->dims.empty() && alloca->res) scalarAllocas.emplace(alloca->res, alloca);
                }
            }

            if (scalarAllocas.empty())
            {
                if (changed) Analysis::AM.invalidate(function);
                return;
            }

            std::unordered_set<Operand*> candidates;
            for (auto& [result, alloca] : scalarAllocas) candidates.insert(result);

            std::unordered_set<Operand*> escaping;
            markEscapingAllocas(function, candidates, escaping);
            for (auto* result : escaping) scalarAllocas.erase(result);

            if (scalarAllocas.empty())
            {
                if (changed) Analysis::AM.invalidate(function);
                return;
            }

            DominatorInfo domInfo = computeDominatorInfo(*cfg);
            if (domInfo.idom.find(0) == domInfo.idom.end())
            {
                if (changed) Analysis::AM.invalidate(function);
                return;
            }

            // 收集每个 alloca 的所有 store 所在块（Defs）。
            std::unordered_map<Operand*, std::unordered_set<size_t>> storeBlocks;
            for (auto& [result, alloca] : scalarAllocas) storeBlocks.emplace(result, std::unordered_set<size_t>{});

            for (auto& [blockId, block] : cfg->id2block)
            {
                if (!block) continue;

                for (Instruction* instruction : block->insts)
                {
                    if (!instruction || instruction->opcode != Operator::STORE) continue;

                    auto* store = static_cast<StoreInst*>(instruction);
                    if (scalarAllocas.find(store->ptr) != scalarAllocas.end())
                        storeBlocks[store->ptr].insert(blockId);
                }
            }

            // 未初始化 load 检查：每个 load 都必须有同块更早的 store，
            // 或者位于一个严格支配该 load 所在块的 store 块之后。
            std::unordered_set<Operand*> promotable;
            for (auto& [result, alloca] : scalarAllocas) promotable.insert(result);

            for (auto& [blockId, block] : cfg->id2block)
            {
                if (!block) continue;

                std::unordered_set<Operand*> storedBeforeInBlock;

                for (Instruction* instruction : block->insts)
                {
                    if (!instruction) continue;

                    if (instruction->opcode == Operator::STORE)
                    {
                        auto* store = static_cast<StoreInst*>(instruction);
                        if (scalarAllocas.find(store->ptr) != scalarAllocas.end())
                            storedBeforeInBlock.insert(store->ptr);
                    }
                    else if (instruction->opcode == Operator::LOAD)
                    {
                        auto* load = static_cast<LoadInst*>(instruction);

                        if (scalarAllocas.find(load->ptr) == scalarAllocas.end()) continue;
                        if (promotable.find(load->ptr) == promotable.end()) continue;
                        if (storedBeforeInBlock.find(load->ptr) != storedBeforeInBlock.end()) continue;

                        bool initialized = false;
                        auto storeIt     = storeBlocks.find(load->ptr);
                        if (storeIt != storeBlocks.end())
                        {
                            for (size_t storeBlockId : storeIt->second)
                            {
                                if (domInfo.strictlyDominates(storeBlockId, blockId))
                                {
                                    initialized = true;
                                    break;
                                }
                            }
                        }

                        if (!initialized) promotable.erase(load->ptr);
                    }
                }
            }

            if (promotable.empty())
            {
                if (changed) Analysis::AM.invalidate(function);
                return;
            }

            for (auto& [result, alloca] : scalarAllocas)
            {
                if (promotable.find(result) == promotable.end()) continue;

                if (promoteAllocaFull(function, *cfg, domInfo, storeBlocks[result], result, alloca->dt))
                    changed = true;
            }

            if (changed) Analysis::AM.invalidate(function);
        }
    }  // namespace

    void Mem2RegPass::runOnFunction(Function& function)
    {
        runBlockLocalMem2Reg(function);
        runFullMem2Reg(function);
    }

}  // namespace ME
