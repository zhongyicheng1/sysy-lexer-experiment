#include <middleend/pass/eliminate_unreachable.h>
#include <middleend/pass/analysis/analysis_manager.h>
#include <middleend/pass/analysis/cfg.h>
#include <middleend/module/ir_block.h>
#include <middleend/module/ir_function.h>
#include <middleend/module/ir_instruction.h>

namespace ME
{
    void EliminateUnreachablePass::runOnFunction(Function& function)
    {
        const size_t blockCountBefore = function.blocks.size();

        // CFG::build 会从入口块做可达性遍历，并从 function.blocks 中移除不可达块。
        auto* cfg = Analysis::AM.get<Analysis::CFG>(function);

        bool changed = function.blocks.size() != blockCountBefore;

        // 在可达块内，第一条终结指令之后的所有指令都属于死代码。
        for (auto& [blockId, block] : cfg->id2block)
        {
            if (!block) continue;

            auto it = block->insts.begin();
            for (; it != block->insts.end(); ++it)
            {
                if (*it && (*it)->isTerminator()) break;
            }

            if (it == block->insts.end()) continue;

            // 保留终结指令本身，删除它之后的全部残留指令。
            ++it;
            while (it != block->insts.end())
            {
                Instruction* inst = *it;
                it                = block->insts.erase(it);
                delete inst;
                changed = true;
            }
        }

        if (changed) Analysis::AM.invalidate(function);
    }

}  // namespace ME
