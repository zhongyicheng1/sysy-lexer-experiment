#include <middleend/pass/dce.h>

#include <middleend/pass/util/use_def.h>
#include <middleend/module/ir_function.h>
#include <middleend/module/ir_block.h>
#include <middleend/module/ir_instruction.h>

#include <set>
#include <vector>
/*它属于基础 SSA 的 DCE（死代码消除），对应 0.5 分。

更准确地说，它不是“删除所有无用指令”，而是做了一个保守的局部死变量消除：

如果某个标量局部变量只有写、没有任何读，就删除它的 alloca 和所有直接写它的 store。
删除条件
标量 alloca
+ 没有 load
+ 没有指针逃逸
→ 删除 alloca 和直接写它的 store
*/
namespace ME
{
    // 目的：删除没有任何 load 使用的标量 alloca，以及直接写它的 store。
    // 流程：buildUseMap 找 alloca 的所有使用者；检查是否全是 load/store；
    //       没有 load 且没有指针逃逸时，把 alloca 和相关 store 一起标记删除。
    void DCEPass::runOnFunction(Function& function)
    {
        // 建立“操作数 -> 使用它的指令列表”的反向索引。
        UseMap uses;
        buildUseMap(function, uses);

        std::set<Instruction*> dead;//记录要删除的aloc和store指令

        // 逐个扫描 alloca，只考虑 dims 为空的标量 alloca。
        for (auto& [blockId, block] : function.blocks)
        {
            (void)blockId;
            for (auto* inst : block->insts)
            {
                if (inst->opcode != Operator::ALLOCA) continue;

                auto* alloca = static_cast<AllocaInst*>(inst);
                if (!alloca->dims.empty()) continue;  // 数组/张量，跳过

                // 查找这个 alloca 结果的所有使用者。
                bool hasLoad = false;
                bool escaped = false;
                std::vector<Instruction*> stores;

                auto it = uses.find(alloca->res);
                if (it != uses.end())
                {
                    for (auto* user : it->second)
                    {
                        // 直接以 alloca 为 ptr 的 load：变量被读取，不能删。
                        if (user->opcode == Operator::LOAD)
                        {
                            auto* load = static_cast<LoadInst*>(user);
                            if (load->ptr == alloca->res) hasLoad = true;
                            else escaped = true;
                        }
                        // 直接以 alloca 为 ptr 的 store：记录，待其它条件满足时一起删。
                        else if (user->opcode == Operator::STORE)
                        {
                            auto* store = static_cast<StoreInst*>(user);
                            if (store->ptr == alloca->res) stores.push_back(user);
                            else escaped = true;
                        }
                        // 被 GEP、call 实参、store 的值等使用：指针逃逸，保留。
                        else
                            escaped = true;
                    }
                }

                // 只要存在 load 或逃逸用法，这个 alloca 就不能按本规则删除。
                if (hasLoad || escaped) continue;

                // 没有 load 也没有逃逸：删除 alloca 和所有写入它的 store。
                dead.insert(alloca);
                for (auto* store : stores) dead.insert(store);
            }
        }

        // 统一重建基本块指令队列并释放被删除的指令对象。
        eraseInstructions(function, dead);
    }
}  // namespace ME
