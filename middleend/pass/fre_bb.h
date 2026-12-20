#ifndef __MIDDLEEND_PASS_FRE_BB_H__
#define __MIDDLEEND_PASS_FRE_BB_H__

#include <interfaces/middleend/pass.h>

namespace ME
{
    /*
     * 基本块内冗余消除（FRE in BasicBlock, Memory + Call）。
     *
     * 在一个基本块内维护：
     *   1. 纯标量表达式的值编号表：相同的算术/比较/转换/GEP 只计算一次；
     *   2. 内存 load 表：相同指针对的 load 复用已有值；
     *   3. store 转发：store 后同一指针的 load 可直接使用 store 的值；
     * 遇到 store 时按别名关系失效 load 表，遇到 call 时保守清空 load 表。
     */
    class FREBasicBlockPass : public FunctionPass
    {
      public:
        FREBasicBlockPass()  = default;
        ~FREBasicBlockPass() = default;

        void runOnFunction(Function& function) override;
    };
}  // namespace ME

#endif  // __MIDDLEEND_PASS_FRE_BB_H__
