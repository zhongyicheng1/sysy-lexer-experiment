#ifndef __MIDDLEEND_PASS_ADCE_H__
#define __MIDDLEEND_PASS_ADCE_H__

#include <interfaces/middleend/pass.h>

namespace ME
{
    /*
     * 激进死代码消除：
     * 以 terminator、store、call 为活跃根，反向标记所有被使用的定义，
     * 删除没有任何活跃使用、也没有副作用的指令。
     *
     * 与 DCE 的区别：DCE 只看“alloca 有没有被 load”，ADCE 跨基本块
     * 看“指令结果最终有没有贡献到副作用或返回值”。
     */
    class ADCEPass : public FunctionPass
    {
      public:
        ADCEPass()  = default;
        ~ADCEPass() = default;

        void runOnFunction(Function& function) override;
    };
}  // namespace ME

#endif  // __MIDDLEEND_PASS_ADCE_H__
