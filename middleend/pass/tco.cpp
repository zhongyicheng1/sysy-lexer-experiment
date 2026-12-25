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
//自递归的尾调用转循环，尾递归 递归调用后面没有别的计算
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
        // 只看最后一条终结指令：无条件 br label看 target，条件 br cond 看 true/false 两个目标。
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
 /*1. 检查函数是否有形参、入口块是否存在
2. 检查入口块是否被其它块跳入
3. 检查入口块是否出现在 phi 的 incoming 中
4. 找每个形参对应的 alloca
5. 找自递归的尾调用：
       call 自身
       后面紧跟 ret
       ret 的值就是 call 的结果
       调用结果只被这个 ret 使用
6. 创建新的循环头块
7. 入口块保留：
       alloca
       形参初始化 store
   函数体移动到新的循环头
8. 入口块无条件跳转到循环头
9. 每个尾调用改写为：
       把新实参 store 回形参 alloca
       br 循环头
10. 删除原来的 call 和 ret
11. AM.invalidate*/
/*不处理：
不是自递归
不是尾调用
调用结果后面还有计算
调用结果被多个地方使用
形参没有对应的 alloca
入口块被其它块跳入
入口块出现在 phi 的 incoming 中*/
    void TCOPass::runOnFunction(Function& function)
    {
         // 没有函数定义或没有形参，不需要处理。
        if (!function.funcDef || function.funcDef->argRegs.empty()) return;
        // 入口块固定为 Block0；不存在就直接返回。
        auto entryIt = function.blocks.find(0);
        if (entryIt == function.blocks.end()) return;
        Block* entry = entryIt->second;
        // 当前函数名，用来判断是不是自递归
        const std::string& selfName = function.funcDef->funcName;
         // TCO 会把入口块改造成 preheader。
        // 入口块如果有其他块跳入，不能直接改成 preheader
        for (auto& [id, block] : function.blocks)
            if (id != 0 && blockBranchesTo(block, 0)) return;
        // 如果某个 phi 的 incoming 来自入口块，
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
             // paramAllocas[i] 保存第 i 个形参对应的 alloca。用于后面实参放在哪个形参，形参位置
        std::vector<AllocaInst*> paramAllocas(function.funcDef->argRegs.size(), nullptr);
            // 入口块中通常有：
    //   store <argReg>, <paramAlloca>
    // 通过这个 store 反查形参对应的 alloca。
        for (auto* inst : entry->insts)//指令的遍历
        {
            if (inst->opcode != Operator::STORE) continue;//只处理 store
            auto* store = static_cast<StoreInst*>(inst);
            for (size_t i = 0; i < function.funcDef->argRegs.size(); ++i)//指令对应参数
            {
                Operand* argReg = function.funcDef->argRegs[i].second;//取第 i 个形参
                if (store->val == argReg)//判断 store 的值是不是这个形参
                {
                    auto it = allocaByRes.find(store->ptr);//查 store 的目标是不是 alloca
                    if (it != allocaByRes.end()) paramAllocas[i] = it->second;//如果是这个alloc记录映射
                }
            }
        }
           // 只要有一个形参没有对应 alloca，就不处理。
        for (auto* a : paramAllocas)
            if (!a) return;  // 形参没有落地 alloca（可能已 mem2reg），不处理

        // 找尾调用：自递归调用，且紧接着就是 ret，ret 值就是调用结果。
        // buildUseMap 用来确认调用结果只被这个 ret 使用，避免误改非尾调用。
        UseMap uses;
        buildUseMap(function, uses);
        // tailCalls 保存所有可以改写的尾调用指令。
        std::set<Instruction*> tailCalls;
        for (auto& [id, block] : function.blocks)
        {
            (void)id;
            for (size_t i = 0; i < block->insts.size(); ++i)
            {
                auto* inst = block->insts[i];
                 // 只处理 call 指令。
                if (inst->opcode != Operator::CALL) continue;
                auto* call = static_cast<CallInst*>(inst);
                // 必须是调用自己。
                if (call->funcName != selfName) continue;
                 // call 后面必须还有一条指令。
                if (i + 1 >= block->insts.size()) continue;
                auto* ret = block->insts[i + 1];
                 // call 后面必须紧跟 ret。
                if (ret->opcode != Operator::RET) continue;
                auto* retInst = static_cast<RetInst*>(ret);
                // ret 必须直接返回 call 的结果。
                if (retInst->res != call->res) continue;
                            // 如果调用有结果，则它只能被这个 ret 使用一次。
            // 否则说明调用之后还有别的地方使用结果，不是尾调用。
                if (call->res)
                {
                    auto it = uses.find(call->res);
                    if (it == uses.end() || it->second.size() != 1) continue;
                }

                tailCalls.insert(call);
            }
        }

        if (tailCalls.empty()) return;    // 没有尾调用，不需要转换。


        // 入口块保留：alloca、参数初始化 store；其余（函数体）移到新的循环头。
        // 新循环头就是“下一次递归调用”要重新执行的函数体入口。
            // ---------- 创建循环头 ----------
    // 新函数体会放到这个块里。
        Block* header = function.createBlock();

    // entryKept：入口块保留的指令；
    // bodyMoved：移动到循环头的函数体。
        std::deque<Instruction*> entryKept;
        std::deque<Instruction*> bodyMoved;

        for (auto* inst : entry->insts)
        {
            bool keep = false;
             // alloca 留在入口块。
            if (inst->opcode == Operator::ALLOCA)
                keep = true;
            else if (inst->opcode == Operator::STORE)
            {   // 形参初始化 store 也留在入口块。因为在循环头刚进入store，又覆盖回去了，
                auto* store = static_cast<StoreInst*>(inst);
                for (size_t i = 0; i < function.funcDef->argRegs.size(); ++i)
                {
                    if (store->val == function.funcDef->argRegs[i].second &&
                        store->ptr == paramAllocas[i]->res)//同时成立说明这是入口处“把第 i 个形参保存到对应 alloca”的那条 store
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
    // 入口块只保留 alloca 和形参初始化；
    // 原来的函数体移到 header。
        entry->insts.swap(entryKept);
        header->insts.swap(bodyMoved);

        // 入口块无条件进入循环头
        entry->insts.push_back(new BrUncondInst(getLabelOperand(header->blockId)));

        // 改写每个尾调用：把实参写回形参 alloca，再跳回循环头。
        // 这样不再产生新的函数调用栈帧，而是复用当前栈帧的变量。
            // 每个尾调用：
    //   call fact(newArgs)
    //   ret callResult
    // 改成：
    //   store newArgs 到形参 alloca
    //   br header
        for (auto& [id, block] : function.blocks)
        {
            (void)id;

            std::deque<Instruction*> rebuilt;
            bool                     changed = false;

            for (size_t i = 0; i < block->insts.size(); ++i)
            {
                Instruction* inst = block->insts[i];

                if (!tailCalls.count(inst)) // 不是尾调用：原样保留。
                {
                    rebuilt.push_back(inst);
                    continue;
                }

                auto* call = static_cast<CallInst*>(inst);
                if (i + 1 >= block->insts.size()) return;// 再次检查 call 后是否有 ret。

                Instruction* next = block->insts[i + 1];
                if (next->opcode != Operator::RET) return;

                for (size_t argIndex = 0; argIndex < call->args.size(); ++argIndex)// 把新实参写入对应形参的 alloca。
                {
                    if (argIndex >= paramAllocas.size()) break;
                    AllocaInst* alloca = paramAllocas[argIndex];
                                    // 新建 store：
                // store call->args[argIndex] 到形参 alloca。
                    StoreInst*  store  = new StoreInst(alloca->dt, call->args[argIndex].second, alloca->res);
                    rebuilt.push_back(store);
                }
                     // 写回参数后跳回函数体开头。
                rebuilt.push_back(new BrUncondInst(getLabelOperand(header->blockId)));
                // 原来的 call 和 ret 被替换，删除它们。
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
        //基本块结构发生变化，失效分析缓存。
        Analysis::AM.invalidate(function);
    }
}  // namespace ME
