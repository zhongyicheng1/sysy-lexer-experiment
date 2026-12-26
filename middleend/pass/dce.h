#ifndef __MIDDLEEND_PASS_DCE_H__
#define __MIDDLEEND_PASS_DCE_H__

#include <interfaces/middleend/pass.h>

namespace ME
{
    /*
     * 基础死代码消除：
     * 对每个 dims 为空的标量 alloca，如果它从未被 load 过，
     * 则删除该 alloca 以及所有直接写它的 store。
     *
     * use 只允许是 load/store；一旦出现 GEP、call 实参、store 的值等
     * “逃逸”用法，就保守地保留。
     */
    class DCEPass : public FunctionPass
    {
      public:
        DCEPass()  = default;
        ~DCEPass() = default;

        void runOnFunction(Function& function) override;
    };
}  // namespace ME

#endif  // __MIDDLEEND_PASS_DCE_H__
