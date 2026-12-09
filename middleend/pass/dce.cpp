#include <middleend/pass/dce.h>

#include <middleend/pass/util/use_def.h>
#include <middleend/module/ir_function.h>
#include <middleend/module/ir_block.h>
#include <middleend/module/ir_instruction.h>

#include <set>
#include <vector>

namespace ME
{
    void DCEPass::runOnFunction(Function& function)
    {
        UseMap uses;
        buildUseMap(function, uses);

        std::set<Instruction*> dead;

        for (auto& [blockId, block] : function.blocks)
        {
            (void)blockId;
            for (auto* inst : block->insts)
            {
                if (inst->opcode != Operator::ALLOCA) continue;

                auto* alloca = static_cast<AllocaInst*>(inst);
                if (!alloca->dims.empty()) continue;  // 数组/张量，跳过

                bool hasLoad = false;
                bool escaped = false;
                std::vector<Instruction*> stores;

                auto it = uses.find(alloca->res);
                if (it != uses.end())
                {
                    for (auto* user : it->second)
                    {
                        if (user->opcode == Operator::LOAD)
                        {
                            auto* load = static_cast<LoadInst*>(user);
                            if (load->ptr == alloca->res) hasLoad = true;
                            else escaped = true;
                        }
                        else if (user->opcode == Operator::STORE)
                        {
                            auto* store = static_cast<StoreInst*>(user);
                            if (store->ptr == alloca->res) stores.push_back(user);
                            else escaped = true;
                        }
                        else
                            escaped = true;
                    }
                }

                if (hasLoad || escaped) continue;

                dead.insert(alloca);
                for (auto* store : stores) dead.insert(store);
            }
        }

        eraseInstructions(function, dead);
    }
}  // namespace ME
