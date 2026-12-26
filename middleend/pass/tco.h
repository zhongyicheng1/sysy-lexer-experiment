#ifndef __MIDDLEEND_PASS_TCO_H__
#define __MIDDLEEND_PASS_TCO_H__

#include <interfaces/middleend/pass.h>

namespace ME
{
    /*
     * 尾递归转循环（Tail Call Optimization for self-recursion）。
     *
     * 支持的形式：
     *   return f(arg0, arg1, ...);          // 自递归且 call 后紧跟 ret
     *
     * 变换方式：
     *   - 把原入口块中“参数 alloca/store”之后的主体移到新的循环头块；
     *   - 入口块保留 alloca 与参数初始化，然后跳转到循环头；
     *   - 每个尾调用改为“把新实参写回形参 alloca + 跳回循环头”。
     *
     * 仅处理形参仍有 alloca 的 IR（因此应放在 Mem2Reg 之前）。
     */
    class TCOPass : public FunctionPass
    {
      public:
        TCOPass()  = default;
        ~TCOPass() = default;

        void runOnFunction(Function& function) override;
    };
}  // namespace ME

#endif  // __MIDDLEEND_PASS_TCO_H__
