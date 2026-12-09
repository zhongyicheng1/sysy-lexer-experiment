#ifndef __MIDDLEEND_PASS_ELIMINATE_UNREACHABLE_H__
#define __MIDDLEEND_PASS_ELIMINATE_UNREACHABLE_H__

#include <interfaces/middleend/pass.h>

namespace ME
{
    /*
     * 删除不可达基本块，以及基本块中终结指令之后不可能执行的指令。
     *
     * 控制流图由框架的 Analysis::CFG 构建；CFG::build 在 DFS 过程中
     * 会把不可达块从 Function::blocks 中移除，本 Pass 额外负责：
     *   1. 触发 CFG 构建；
     *   2. 删除每个可达块里 terminator 之后的残留指令；
     *   3. 失效该函数的分析缓存。
     */
    class EliminateUnreachablePass : public FunctionPass
    {
      public:
        EliminateUnreachablePass()  = default;
        ~EliminateUnreachablePass() = default;

        void runOnFunction(Function& function) override;
    };
}  // namespace ME

#endif  // __MIDDLEEND_PASS_ELIMINATE_UNREACHABLE_H__
