#ifndef __MIDDLEEND_PASS_GVN_GCM_H__
#define __MIDDLEEND_PASS_GVN_GCM_H__

#include <interfaces/middleend/pass.h>

namespace ME
{
    /*
     * 标量全局值编号 + 全局代码移动（GVN/GCM）。
     *
     * 1. 基于支配树的 GVN：在支配树先序遍历中维护表达式表，
     *    在支配范围内复用相同的算术/比较/转换/GEP 表达式；
     * 2. GCM：对在多个分支中重复出现的纯标量表达式，
     *    尝试把其中一份提升到这些基本块的最近公共支配块（LCA），
     *    从而删除其他分支中的重复计算。
     *
     * 只处理非除法/取余的纯指令，避免把可能除零的运算推测执行。
     */
    class GVNGCMpass : public FunctionPass
    {
      public:
        GVNGCMpass()  = default;
        ~GVNGCMpass() = default;

        void runOnFunction(Function& function) override;
    };
}  // namespace ME

#endif  // __MIDDLEEND_PASS_GVN_GCM_H__
