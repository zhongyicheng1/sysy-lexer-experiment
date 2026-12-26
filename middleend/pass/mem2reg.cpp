#include <middleend/pass/mem2reg.h>
#include <middleend/pass/util.h>
#include <middleend/pass/analysis/analysis_manager.h>
#include <middleend/pass/analysis/cfg.h>
#include <middleend/pass/analysis/dominfo.h>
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
        // 用来描述一个标量 alloca 在简单 mem2reg 中的访问情况：
        // 是否只在一个块内访问、是否跨块、首次访问是否为 store、是否可提升。
        struct AllocaAccessInfo
        {
            Block* accessBlock        = nullptr;
            bool   hasAccess          = false;
            bool   firstAccessIsStore = false;
            bool   multipleBlocks     = false;
            bool   promotable         = false;
        };

        // 给定一个操作数 value，如果它本身是某个 load 的结果，就沿着 loadValues 映射继续追溯，直到找到最终的 SSA 值。
        // loadValues：
        //key   = 某个 load 的结果操作数
        //value = 这个 load 结果应该替换成的值
        Operand* resolveLoad(Operand* value, const std::unordered_map<Operand*, Operand*>& loadValues)
        {
            if (!value) return nullptr;
                // 在映射表中查找 value。
        // 如果 value 不是某个 load 的结果，说明它本身就是最终值。
            auto it = loadValues.find(value);
            if (it == loadValues.end()) return value;
            //记录已经走过的值，防止异常映射形成环。
            std::unordered_set<Operand*> visiting;
            visiting.insert(value);
            value = it->second;
            //先走到 value 映射的目标。
            while (value)    // 继续追溯：只要当前值还是一个 load 结果，就继续往前走。
            {
                auto next = loadValues.find(value);
                if (next == loadValues.end()) return value;//// value 不是 load 结果了：它就是最终值。

                // 有效 SSA 不应该出现环；这里做一个保护，避免死循环。
                if (!visiting.insert(value).second) return value;
                value = next->second;
            }

            return nullptr;
        }

        // 标量 alloca 的地址只允许作为 load/store 的 ptr 出现；
        // 其余任何值使用都视为逃逸。
        // candidates 保存所有候选 alloca 的结果操作数（例如 %x）。
// escaping 输出所有“地址被非直接 load/store 使用”的 alloca。
        void markEscapingAllocas(
            Function& function, const std::unordered_set<Operand*>& candidates, std::unordered_set<Operand*>& escaping)
        {
            if (candidates.empty()) return;
            // mark作用：如果这个 operand 正好是候选 alloca 的地址，→ 把这个 alloca 地址放入 escaping
            auto mark = [&](Operand* operand) {
                if (operand && candidates.find(operand) != candidates.end()) escaping.insert(operand);
            };
            // 遍历函数的所有基本块和指令。
            for (auto& [blockId, block] : function.blocks)
            {
                if (!block) continue;

                for (Instruction* instruction : block->insts)
                {
                    if (!instruction) continue;
                                // load 的 ptr 使用是允许的。
            // 直接 load 变量地址不算逃逸，所以整个 load 跳过。
                    if (dynamic_cast<LoadInst*>(instruction)) continue;

                    if (auto* store = dynamic_cast<StoreInst*>(instruction))
                    {
                                        // store 的 ptr 是直接写变量，允许。
                // 但 store 的 val 如果正好是 alloca 地址，
                // 说明地址被当作普通值存到了别处，属于逃逸。
                        mark(store->val);
                        continue;
                    }

                    if (auto* arith = dynamic_cast<ArithmeticInst*>(instruction))
                    {
                        // 地址参与算术运算，说明它不再是简单局部变量地址。
                        mark(arith->lhs);
                        mark(arith->rhs);
                        continue;
                    }

                    if (auto* icmp = dynamic_cast<IcmpInst*>(instruction))
                    {
                        // 地址参与整数比较。
                        mark(icmp->lhs);
                        mark(icmp->rhs);
                        continue;
                    }

                    if (auto* fcmp = dynamic_cast<FcmpInst*>(instruction))
                    {
                        // 地址参与浮点比较。
                        mark(fcmp->lhs);
                        mark(fcmp->rhs);
                        continue;
                    }

                    if (auto* gep = dynamic_cast<GEPInst*>(instruction))
                    {
                                        // 地址用于 GEP，可能是在计算数组元素地址。
                // basePtr 和下标都是地址使用。
                        mark(gep->basePtr);
                        for (Operand* index : gep->idxs) mark(index);
                        continue;
                    }

                    if (auto* call = dynamic_cast<CallInst*>(instruction))
                    {
                         // 地址作为函数实参，被调用者可能读写它。
                        for (auto& arg : call->args) mark(arg.second);
                        continue;
                    }

                    if (auto* ret = dynamic_cast<RetInst*>(instruction))
                    {
                         // 地址作为返回值。
                        mark(ret->res);
                        continue;
                    }

                    if (auto* br = dynamic_cast<BrCondInst*>(instruction))
                    {
                        // 地址作为条件参与分支。
                        mark(br->cond);
                        continue;
                    }

                    if (auto* phi = dynamic_cast<PhiInst*>(instruction))
                    {
                         // 地址作为 phi 的 incoming 值。
                        for (auto& entry : phi->incomingVals) mark(entry.second);
                        continue;
                    }

                    if (auto* si2fp = dynamic_cast<SI2FPInst*>(instruction))
                    {
                        // 地址被整型转浮点使用。
                        mark(si2fp->src);
                        continue;
                    }

                    if (auto* fp2si = dynamic_cast<FP2SIInst*>(instruction))
                    {
                        // 地址被浮点转整型使用。
                        mark(fp2si->src);
                        continue;
                    }

                    if (auto* zext = dynamic_cast<ZextInst*>(instruction))
                    {
                          // 地址被零扩展使用。
                        mark(zext->src);
                        continue;
                    }

                    // AllocaInst 的 res 是定义；BrUncondInst 的目标是 label，
                    // 都不是候选 alloca 结果的 SSA 值使用。
                }
            }
        }

        // 目的：沿支配树递归完成一个 alloca 的变量重命名。
        // 流程：
        //   1. 进入块时，如果该块有 phi，把 phi 结果压栈；
        //   2. 遇到 load：用栈顶当前值替换 load 结果；
        //   3. 遇到 store：把 store 的值压栈；
        //   4. 为后继块中的 phi 填写当前块的 incoming 值；
        //   5. 沿支配树处理孩子，离开块时弹出本块压入的值。
        //最终得到 loadValues 映射表：replacements[load 结果] = 该 load 应替换成的最终值
        bool renameBlock(size_t blockId, const Analysis::CFG& cfg, const Analysis::DomInfo& domInfo,
            const std::unordered_map<size_t, PhiInst*>& phiAt, Operand* allocaRes, std::vector<Operand*>& stack,
            std::unordered_map<Operand*, Operand*>& replacements)
            /*blockId	当前正在处理的基本块编号
                cfg	控制流图，用于查块和后继
                domInfo	支配树，用于沿支配树递归
                phiAt	blockId -> 这个 alloca 在该块插入的 phi
                allocaRes	当前正在提升的 alloca 地址
                stack	当前路径上的值栈
                replacements	load 结果 -> 应替换成的值*/
        {// 检查 blockId 是否有效。
            auto blockIt = cfg.id2block.find(blockId);
            if (blockIt == cfg.id2block.end() || !blockIt->second) return false;
  
            Block* block          = blockIt->second;
             // 记录本块压入了多少个值，离开时需要全部弹出。
            size_t pushed         = 0;
    // 进入块：如果该块有 phi，phi 的结果就是当前路径上的变量值。
            auto phiIt = phiAt.find(blockId);
            if (phiIt != phiAt.end())
            {
                stack.push_back(phiIt->second->res);
                ++pushed;//这个块有Phi,是 alloca 的汇合块：%x = phi [ 值1, 前驱1 ], [ 值2, 前驱2 ]所以压入了x，离开时要弹出。
            }
             // 按顺序处理块内指令。
            for (Instruction* instruction : block->insts)
            {
                if (!instruction) continue;

                if (instruction->opcode == Operator::LOAD)
                {// 只处理当前正在提升的 alloca 的 load
                    auto* load = static_cast<LoadInst*>(instruction);
                    if (load->ptr != allocaRes) continue;
            // 当前路径上没有值，无法替换这个 load。
                    if (stack.empty() || !load->res) return false;
                                // 记录这个 load 的结果应替换成栈顶当前值。
            // resolveLoad 继续追溯可能存在的 load 链。
                    replacements[load->res] = resolveLoad(stack.back(), replacements);// load 结果 -> 应替换成当前栈顶
                }
                else if (instruction->opcode == Operator::STORE)
                {// 只处理写当前 alloca 的 store。
                    auto* store = static_cast<StoreInst*>(instruction);
                    if (store->ptr != allocaRes) continue;

                    if (!store->val) return false;
                                // store 使变量获得新值，把这个值压栈。
            // 如果 store 的值本身是某个 load 的结果，
            // 也要通过 resolveLoad 追溯成最终值。
                    stack.push_back(resolveLoad(store->val, replacements));
                    ++pushed;//有store代表栈顶更新成新的了，压入这个值
                }
            }

            if (blockId >= cfg.G_id.size()) return false;

            // 为后继块中的 phi 填入来自当前块的 incoming 值。
            std::unordered_set<size_t> seenSuccessors;
            for (size_t successorId : cfg.G_id[blockId])
            {// 同一个后继只填一次 incoming，避免重复。
                if (!seenSuccessors.insert(successorId).second) continue;

                auto successorPhi = phiAt.find(successorId);
                if (successorPhi == phiAt.end()) continue;
                // 当前路径上必须有值，才能作为 incoming 的 value。
                if (stack.empty()) return false;
                        // 后继 phi 的 incoming：
                    // value = 当前块结束时的值
                    // label = 当前块编号
                successorPhi->second->addIncoming(resolveLoad(stack.back(), replacements), getLabelOperand(blockId));
            }
    // 沿支配树处理当前块的孩子。递归 DFS：沿支配树保证：父块的值先被处理 子块才能继承父块的当前值
    /*进入块：
    处理块本身的指令
    给后继块的 phi 填 incoming
    对支配树的每个孩子：
        递归 renameBlock(child)
离开块：
    弹出本块压入的值*/
            const auto& domTree = domInfo.getDomTree();
            if (blockId < domTree.size())
            {
                for (size_t child : domTree[blockId])
                {
                    if (!renameBlock(
                            child, cfg, domInfo, phiAt, allocaRes, stack, replacements))
                        return false;
                }
            }
    // 离开本块：弹出本块压入的所有值。恢复之前状态，其他函数可能也用这个栈。
            for (size_t i = 0; i < pushed; ++i) stack.pop_back();
            return true;
        }

        // 目的：完整提升一个跨块标量 alloca。
// 流程：
//   1. 从定义块出发，在支配边界上迭代插入 phi；
//   2. 沿支配树调用 renameBlock，记录 load 的替换值；
//   3. 检查所有 load 是否都得到替换值；
//   4. 检查替换值是否已经追溯到最终值；
//   5. 失败则撤销插入的 phi；
//   6. 成功则替换 load 的使用，并删除 load/store/alloca。
//先根据定义块的支配边界插入空 phi，并用 phi 继续迭代；再沿支配树给 phi 填 incoming、记录 load 的替换值；
// 最后替换 load 结果的使用，并删除 load/store/alloca，保留 phi。
        bool promoteAllocaFull(Function& function, const Analysis::CFG& cfg, const Analysis::DomInfo& domInfo,
            const std::unordered_set<size_t>& definitionBlocks, Operand* allocaRes, DataType dataType)
        {
            std::unordered_map<size_t, PhiInst*>            phiAt;// blockId -> 这个 alloca 在该块插入的 phi。
            std::vector<std::pair<size_t, PhiInst*>>        insertedPhis;    // 记录本函数插入过的 phi，失败时用来撤销。
            std::unordered_set<size_t>                      hasPhi;// 防止同一个块重复插 phi。
            std::vector<size_t>                             worklist(
                definitionBlocks.begin(), definitionBlocks.end());    // 工作队列从所有 store 所在块开始。
    // 注意 definitionBlocks 是集合，同一个块多个 store 只算一个定义块。

            // ---------- 1. 在支配边界上迭代插 phi ----------
            while (!worklist.empty())
            {
                size_t blockId = worklist.back();
                worklist.pop_back();

                const auto& frontier = domInfo.getDomFrontier();
                if (blockId >= frontier.size()) continue;

                for (size_t phiBlockId : frontier[blockId])
                {
                    // 这个块已经插过 phi，跳过。
                    if (!hasPhi.insert(phiBlockId).second) continue;

                    auto blockIt = cfg.id2block.find(phiBlockId);
                    if (blockIt == cfg.id2block.end() || !blockIt->second) continue;//没有不插

                    Block* phiBlock = blockIt->second;
                     // phi 必须插在块头已有 phi 的后面。
                    auto   insertIt = phiBlock->insts.begin();
                    while (insertIt != phiBlock->insts.end() && *insertIt &&
                           (*insertIt)->opcode == Operator::PHI)
                        ++insertIt;
                    //新建 phi，结果使用一个新的寄存器。
                    auto* phi = new PhiInst(dataType, getRegOperand(function.getNewRegId()));
                    phiBlock->insts.insert(insertIt, phi);

                    phiAt[phiBlockId] = phi;
                    insertedPhis.push_back({phiBlockId, phi});
            // phi 本身也是新的定义，所以它所在的块也要继续处理。
            // 如果它本来就是定义块，它已经在初始 worklist 中。
                    if (definitionBlocks.find(phiBlockId) == definitionBlocks.end())
                        worklist.push_back(phiBlockId);
                }
            }
// replacements：load 结果 -> 当前 SSA 值。
            std::vector<Operand*>                          stack;
            std::unordered_map<Operand*, Operand*>         replacements;
// ---------- 2. 沿支配树重命名 ----------
            bool ok = renameBlock(0, cfg, domInfo, phiAt, allocaRes, stack, replacements);
// ---------- 3. 检查所有 load 是否都有替换值 ----------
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
// ---------- 4. 把替换值解析成最终值 ----------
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
                    delete phi;// 失败时没有修改原有指令，只撤销了 phi。
                }
                return false;
            }

            bool changed = false;

            if (!finalReplacements.empty())
            {
                replaceAllUsesInFunction(function, finalReplacements);
                changed = true;
            }
  // ---------- 7. 删除这个 alloca 的 load/store/alloca ----------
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

        // 目的：B2 的块内快速路径。
        //简单 mem2reg 确实分成两大块：前面只做分析、记录和完整性检查，判断哪些 alloca 可以提升、每个 load 应替换成什么值；
        // 后面才真正替换所有使用 load 结果的地方，并删除 load、store、alloca。真正执行替换的函数是 middleend/pass/util.cpp 中的 replaceAllUsesInFunction。
        // 只处理所有访问都在同一个基本块、第一次访问是 store 的标量 alloca；
        // 不跨块、不插 phi，直接维护块内当前值并替换 load。
        // 目的：简单 mem2reg（块内快速路径）。
// 只处理满足以下条件的标量 alloca：
//   1. 所有 load/store 都发生在同一个基本块；
//   2. 第一次访问是 store；
//   3. 地址没有逃逸。
// 满足条件时，用块内“当前值”替换 load，不需要 phi；
// 处理不了的 alloca 留给后面的 runFullMem2Reg。
/*allocas        ：每个标量变量的访问信息
recordAccess   ：只记录 load/store 访问，不修改指令
promotable     ：同块 + 第一次是 store + 未逃逸
currentValue   ：块内当前 SSA 值currentValue[%x] 表示：当前块内，变量 %x 当前的 SSA 值是哪个操作数
loadValues     ：load 结果 -> 应替换成的值
finalValues    ：解析后的最终替换值
先替换         ：replaceAllUsesInFunction
再删除         ：load、store、alloca
最后           ：AM.invalidate*/
        void runBlockLocalMem2Reg(Function& function)
        {    // 保存“alloca 结果 -> 访问信息”。
    // key 是 alloca 的结果操作数，也就是局部变量地址。
            std::unordered_map<Operand*, AllocaAccessInfo> allocas;
 // ---------- 1. 收集所有标量 alloca ----------
            for (auto& [blockId, block] : function.blocks)
            {
                if (!block) continue;

                for (Instruction* instruction : block->insts)
                {
                    if (!instruction || instruction->opcode != Operator::ALLOCA) continue;

                    auto* alloca = static_cast<AllocaInst*>(instruction);
                      // dims 为空才是标量；res 是 alloca 的结果地址。
                      // alloca->res 是分配得到的地址操作数，例如 %x。
                    if (alloca->dims.empty() && alloca->res) allocas.emplace(alloca->res, AllocaAccessInfo{});
                }
            }
// 没有标量 alloca，整个简单路径无事可做。
            if (allocas.empty()) return;
    // ---------- 2. 排除地址逃逸的 alloca ----------
    // 把所有标量 alloca 的结果放进 candidates。
            std::unordered_set<Operand*> candidates;
            for (auto& [result, info] : allocas) candidates.insert(result);
 // escaping 保存“地址被非直接 load/store 使用”的 alloca。
            std::unordered_set<Operand*> escaping;
            markEscapingAllocas(function, candidates, escaping);
            // 从候选表中删除逃逸 alloca，后续不再处理它们。
            for (auto* result : escaping) allocas.erase(result);

            if (allocas.empty()) return;
    // ---------- 3. 记录每个 alloca 的访问情况 ----------
     // 这个 lambda 在遍历到某条 load/store 时调用。
    // [&] 表示按引用捕获外层变量，因此可以在 lambda 里修改 allocas。
    // 参数：
    //   pointer：load/store 的地址操作数，也就是某个 alloca 的结果；
    //   block  ：这次访问所在的基本块；
    //   isStore：load 传 false，store 传 true。
            auto recordAccess = [&](Operand* pointer, Block* block, bool isStore) {
                auto it = allocas.find(pointer);
                if (it == allocas.end()) return; // 这个指针不是我们收集的标量 alloca，不处理。

                AllocaAccessInfo& info = it->second;
                if (!info.hasAccess)
                {// 第一次访问：记录所在块和访问类型。
                    info.hasAccess          = true;
                    info.accessBlock        = block;
                    info.firstAccessIsStore = isStore;
                }
                else if (info.accessBlock != block)
                {// 至少出现了两个不同块的访问，说明不是纯块内情况。不是块内简单路径，后续交给 runFullMem2Reg 处理。
                    info.multipleBlocks = true;
                }
            };//在 allocas 表中查找这个地址。找到：说明是我们正在处理的标量 alloca；找不到：不是目标，直接返回
 // 遍历所有 load/store，记录对 alloca 的访问。
            for (auto& [blockId, block] : function.blocks)
            {
                if (!block) continue;

                for (Instruction* instruction : block->insts)
                {
                    if (!instruction) continue;

                    if (instruction->opcode == Operator::LOAD)
                    {
                        auto* load = static_cast<LoadInst*>(instruction);
                        // load 的 ptr 是变量地址，说明发生了读访问。
                        recordAccess(load->ptr, block, false);//记录读
                    }
                    else if (instruction->opcode == Operator::STORE)
                    {
                        auto* store = static_cast<StoreInst*>(instruction);
                         // store 的 ptr 是变量地址，说明发生了写访问。
                        recordAccess(store->ptr, block, true);
                    }
                }
            }
    // ---------- 4. 判断哪些 alloca 可走简单路径 ----------
            bool hasPromotable = false;
            for (auto& [result, info] : allocas)
            {
                        // 可提升条件：对应下面三个标志
        //   有访问；
        //   访问不跨块；
        //   第一次访问必须是 store。
                info.promotable = info.hasAccess && !info.multipleBlocks && info.firstAccessIsStore;
                hasPromotable   = hasPromotable || info.promotable;
            }

            if (!hasPromotable) return;
// currentValue[alloca] 表示当前块内这个变量对应的 SSA 值。
  // 初始化为 nullptr，表示还没有遇到这个变量的 store。
            std::unordered_map<Operand*, Operand*> currentValue;
            for (auto& [result, info] : allocas)
            {
                if (info.promotable) currentValue.emplace(result, nullptr);
            }

            // loadValues[loadResult] 表示这个 load 结果应该被替换成哪个当前值。
            std::unordered_map<Operand*, Operand*> loadValues;
    // ---------- 5. 块内传播当前值 ----------
    // 遇到 store：更新 currentValue；
    // 遇到 load：记录 load 结果 -> currentValue。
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
                        // 不是我们收集的可提升 alloca，跳过。
                        if (infoIt == allocas.end() || !infoIt->second.promotable) continue;
                // store 的值成为当前变量的新值。
                // resolveLoad 用来把“另一个 load 的结果”继续向前追溯，
                // 避免最终替换成马上要删除的 load 结果。
                        currentValue[store->ptr] = resolveLoad(store->val, loadValues);
                    }
                    else if (instruction->opcode == Operator::LOAD)
                    {
                        auto* load = static_cast<LoadInst*>(instruction);

                        auto infoIt = allocas.find(load->ptr);
                          // 不是可提升 alloca，跳过。
                        if (infoIt == allocas.end() || !infoIt->second.promotable) continue;
                // 当前没有已确定的当前值，或者 load 没有结果：
                 // 这个 load 无法在简单路径中替换。
                // 不记录；后面统一检查时会退回完整 mem2reg。
                        auto valueIt = currentValue.find(load->ptr);
                        if (valueIt == currentValue.end() || !valueIt->second || !load->res) continue;
 // 这个 load 的结果就是当前 SSA 值。记录这个 load 的结果应该使用哪个当前值。
                        loadValues[load->res] = resolveLoad(valueIt->second, loadValues);
                    }
                }
            }
    // ---------- 6. 检查所有 load 是否都有替换值 ----------
    // 如果某个可提升 alloca 的 load 没有被记录到 loadValues，
    // 就不能安全删除 alloca；这里直接整体退出，避免只改一部分。整体推出简单路径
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
    // ---------- 7. 解析最终值 ----------
    // finalValues[loadResult] = 替换后的最终值。
            // 在删除之前完成所有 load 结果的最终值解析。
            std::unordered_map<Operand*, Operand*> finalValues;

            for (auto& [loadResult, value] : loadValues)
            {
                Operand* resolved = resolveLoad(value, loadValues);
                        // 如果解析完仍然是一个 load 结果，说明替换链没有结束；
        // 这种情况下放弃整个简单路径。
                if (loadValues.find(resolved) != loadValues.end()) return;

                finalValues[loadResult] = resolved;
            }

            bool changed = false;
    // ---------- 8. 替换 load 结果的所有使用 ----------

            if (!finalValues.empty())
            {
                // 批量一次扫描完成所有 load 结果的使用替换。
                replaceAllUsesInFunction(function, finalValues);
                changed = true;
            }
// 收集真正可提升的 alloca 集合。它只是把可提升的 alloca 地址收集成一个集合：删除时查这个表删除
            std::unordered_set<Operand*> promotedAllocas;
            for (auto& [result, info] : allocas)
            {
                if (info.promotable) promotedAllocas.insert(result);
            }
    // ---------- 9. 删除 load、store、alloca ----------
    // 删除顺序在替换之后：
    //   - 已被替换的 load；
    //   - 目标是被提升 alloca 的 store；
    //   - 被提升的 alloca 本身。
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
                              // 这个 load 的结果已经被替换，可以删除。
                            remove     = finalValues.find(load->res) != finalValues.end();
                        }
                        else if (instruction->opcode == Operator::STORE)
                        {
                            auto* store = static_cast<StoreInst*>(instruction);
                              // store 的目标是被提升的 alloca，可以删除。
                            remove      = promotedAllocas.find(store->ptr) != promotedAllocas.end();
                        }
                        else if (instruction->opcode == Operator::ALLOCA)
                        {
                            auto* alloca = static_cast<AllocaInst*>(instruction);
                             // alloca 本身也可以删除。
                            remove       = promotedAllocas.find(alloca->res) != promotedAllocas.end();
                        }
                    }

                    if (remove)
                    {
                         // 从 deque 中移除，并释放指令对象。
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
 // 指令结构发生变化，失效分析缓存。
            if (changed) Analysis::AM.invalidate(function);
        }

        // 目的：B3 的完整 mem2reg。
        // 处理跨块标量 alloca：先用 DomInfo 的支配边界插 phi，
        // 再沿支配树重命名，最后把 alloca/load/store 删除。
        
// 它本身不负责插 phi/重命名，只负责：
//   1. 收集标量 alloca；
//   2. 排除逃逸；
//   3. 获取 DomInfo；
//   4. 收集 store 定义块；
//   5. 检查 load 之前是否有确定定义；
//   6. 对每个可提升 alloca 调用 promoteAllocaFull。
        void runFullMem2Reg(Function& function)
        {   // ---------- 1. 快速判断是否存在标量 alloca ----------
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

            if (!hasScalarAlloca) return;// 没有标量 alloca，完整 mem2reg 无事可做。
   // ---------- 2. 获取 CFG ----------
            const size_t blocksBefore = function.blocks.size();
            auto*        cfg          = Analysis::AM.get<Analysis::CFG>(function);
                // CFG::build 可能会删除不可达块。
    // 如果函数块数发生变化，说明 CFG 也已经修改了函数。
            bool         changed      = function.blocks.size() != blocksBefore;
 // 入口块 0 必须存在。
            if (cfg->id2block.find(0) == cfg->id2block.end())
            {
                if (changed) Analysis::AM.invalidate(function);
                return;
            }
// ---------- 3. 再次收集所有标量 alloca ----------
            std::unordered_map<Operand*, AllocaInst*> scalarAllocas;//scalarAllocas[%x] = 指向这条 alloca 指令的指针
            for (auto& [blockId, block] : cfg->id2block)
            {
                if (!block) continue;

                for (Instruction* instruction : block->insts)
                {
                    if (!instruction || instruction->opcode != Operator::ALLOCA) continue;

                    auto* alloca = static_cast<AllocaInst*>(instruction);
                    if (alloca->dims.empty() && alloca->res) scalarAllocas.emplace(alloca->res, alloca);// 只收集标量 alloca，key 是 alloca 的结果操作数。
                }
            }

            if (scalarAllocas.empty())
            {
                if (changed) Analysis::AM.invalidate(function);
                return;
            }
    // ---------- 4. 排除地址逃逸的 alloca ----------
            std::unordered_set<Operand*> candidates;
            for (auto& [result, alloca] : scalarAllocas) candidates.insert(result);

            std::unordered_set<Operand*> escaping;
            markEscapingAllocas(function, candidates, escaping);//前面的标记可用的alloca，逃逸的放进 escaping
             // 地址逃逸的 alloca 不能提升，从候选表删除。
            for (auto* result : escaping) scalarAllocas.erase(result);

            if (scalarAllocas.empty())
            {
                if (changed) Analysis::AM.invalidate(function);
                return;
            }
   // ---------- 5. 获取统一的 DomInfo ----------
            // 统一从 DomInfo 获取支配树，不再在 Pass 内单独计算。
            auto* domInfoPtr = Analysis::AM.get<Analysis::DomInfo>(function);
            if (!domInfoPtr)
            {
                if (changed) Analysis::AM.invalidate(function);
                return;//为取到结果
            }
            const auto& domInfo = *domInfoPtr;
            const auto& immDom  = domInfo.getImmDom();//取 immDom块编号 -> 直接支配者块编号
            if (immDom.empty() || immDom[0] != 0)
            {
                if (changed) Analysis::AM.invalidate(function);
                return;
            }//检查根

              // ---------- 6. 收集每个 alloca 的 store 所在块 ----------
    // storeBlocks[%x] = { 包含 store %x 的块编号 }
    // 同一个块里多个 store 会去重，只保留一个块编号。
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
    // ---------- 7. 用 idom 链判断严格支配 ----------
    // strictlyDominates(a, b)：a 是否严格支配 b。
            // 未初始化 load 检查：每个 load 都必须有同块更早的 store，
            // 或者位于一个严格支配该 load 所在块的 store 块之后。
            // DomInfo 提供 idom 向量：沿 idom 链判断 a 是否严格支配 b。
            auto strictlyDominates = [&](size_t a, size_t b) {
                if (a == b) return false;
                size_t cur = b;
                while (cur != 0)
                {
                    if (cur >= immDom.size()) return false;
                    cur = static_cast<size_t>(immDom[cur]);
                    if (cur == a) return true;
                }
                return a == 0;    // 0 支配所有可达块。
            };
    // ---------- 8. 检查 load 之前是否有确定定义 ----------
    // 初始认为所有非逃逸 scalar alloca 都可提升，
    // 后面发现某个 load 之前没有确定定义，就把它从 promotable 删除。
            std::unordered_set<Operand*> promotable;
            for (auto& [result, alloca] : scalarAllocas) promotable.insert(result);
//promotable 初始包含所有标量 alloca且已经排除逃逸的 alloca
            for (auto& [blockId, block] : cfg->id2block)
            {
                if (!block) continue;
// 记录当前块中，在当前位置之前已经写过的变量。
                std::unordered_set<Operand*> storedBeforeInBlock;
          // 按顺序扫描块内指令。
                for (Instruction* instruction : block->insts)
                {
                    if (!instruction) continue;
// 遇到 store：记录它写了哪个候选标量 alloca。
                    if (instruction->opcode == Operator::STORE)
                    {
                        auto* store = static_cast<StoreInst*>(instruction);
                          // 只记录指向候选标量 alloca 的 store。
                        if (scalarAllocas.find(store->ptr) != scalarAllocas.end())
                            storedBeforeInBlock.insert(store->ptr);
                    }
                    else if (instruction->opcode == Operator::LOAD)
                    { // 遇到 load：检查它之前是否有确定定义。
                        auto* load = static_cast<LoadInst*>(instruction);
                        // 不是候选标量 alloca 的 load，跳过。
                        if (scalarAllocas.find(load->ptr) == scalarAllocas.end()) continue;
                         // 这个 alloca 已经被判定不能提升，没必要再检查。
                        if (promotable.find(load->ptr) == promotable.end()) continue;
                         // 同一个块里 load 之前已经 store，安全。
                        if (storedBeforeInBlock.find(load->ptr) != storedBeforeInBlock.end()) continue;
                            // 情况二：
            // 同块前面没有 store，则必须存在某个 store 所在块
            // 严格支配当前 load 所在块。
                        // 支配的意思是：
            //   从入口到当前块的所有路径都经过那个 store 块。
            // 因此那个 store 一定会在 load 之前执行。
                        bool initialized = false;//假设当前 load 之前没有确定定义
                        auto storeIt     = storeBlocks.find(load->ptr);//load->ptr 再之前记录的storeBlocks里查表
                        if (storeIt != storeBlocks.end())
                        {
                            for (size_t storeBlockId : storeIt->second)
                            {
                                if (strictlyDominates(storeBlockId, blockId))
                                {
                                    initialized = true;//为真说明能支配Load就可以使用
                                    break;
                                }
                            }
                        }
                        // load 之前没有确定定义，不能安全提升。
                        if (!initialized) promotable.erase(load->ptr);
                    }
                }
            }
// 如果所有候选都被排除了，就不需要继续做完整 mem2reg。
            if (promotable.empty())
            {
                if (changed) Analysis::AM.invalidate(function);
                return;
            }
// ---------- 9. 逐个完整提升 ----------
            for (auto& [result, alloca] : scalarAllocas)
            {
                if (promotable.find(result) == promotable.end()) continue;

                if (promoteAllocaFull(function, *cfg, domInfo, storeBlocks[result], result, alloca->dt))
                    changed = true;
            }

            if (changed) Analysis::AM.invalidate(function);
        }
    }  // namespace

    // 目的：Mem2RegPass 的入口，先走块内快速路径，再走完整跨块路径。
    void Mem2RegPass::runOnFunction(Function& function)
    {
        runBlockLocalMem2Reg(function);
        runFullMem2Reg(function);
    }

}  // namespace ME
