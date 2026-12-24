#include <middleend/pass/eliminate_unreachable.h>

#include <middleend/pass/analysis/analysis_manager.h>
#include <middleend/pass/analysis/cfg.h>
#include <middleend/module/ir_function.h>
#include <middleend/module/ir_block.h>
#include <middleend/module/ir_instruction.h>

#include <deque>

namespace ME
{
    // 目的：删除不可达基本块，以及可达块中 terminator 之后的残留指令。
    // 流程：先用框架 CFG 做可达性分析，再逐块截断 terminator 之后的指令，
    //       最后失效分析缓存，避免后续 Pass 读到旧 CFG。
    void EliminateUnreachablePass::runOnFunction(Function& function)
    {
        // 触发 CFG 分析。CFG::build 会从入口块 DFS，并把不可达基本块
        // 从 function.blocks 中移除。
        Analysis::AM.get<Analysis::CFG>(function);

        // CFG 只负责块级可达性；每个块内 terminator 之后还可能残留
        // 指令（例如 return 之后继续生成的语句），这里统一删除。
        for (auto& [blockId, block] : function.blocks)
        {
            (void)blockId;

            // kept 保存“到 terminator 为止”的指令；terminated 之后全部丢弃。
            bool                     terminated = false;
            std::deque<Instruction*> kept;

            for (auto* inst : block->insts)
            {
                if (terminated)
                {
                    delete inst;
                    continue;
                }

                kept.push_back(inst);
                if (inst->isTerminator()) terminated = true;
            }

            block->insts.swap(kept);
        }

        // 块的集合和指令都发生了变化，失效该函数的分析缓存。
        Analysis::AM.invalidate(function);
    }
}  // namespace ME
