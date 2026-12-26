#ifndef __MIDDLEEND_PASS_LICM_H__
#define __MIDDLEEND_PASS_LICM_H__

#include <interfaces/middleend/pass.h>

namespace ME
{
    /*
     * 循环不变量外提（保守版）：
     * - 用 CFG 的 DFS 树识别回边，回边目标作为循环头；
     * - 由回边构造自然循环；
     * - 只处理“唯一的循环外前驱且该前驱只跳转到循环头”的循环（preheader）；
     * - 只外提纯指令：算术、比较、转换、GEP，以及不会别名的标量 load；
     * - 整数除法/取余只在除数是非零立即数时外提。
     */
    class LICMPass : public FunctionPass
    {
      public:
        LICMPass()  = default;
        ~LICMPass() = default;

        void runOnFunction(Function& function) override;
    };
}  // namespace ME

#endif  // __MIDDLEEND_PASS_LICM_H__
