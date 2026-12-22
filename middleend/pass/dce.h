#ifndef __MIDDLEEND_PASS_DCE_H__
#define __MIDDLEEND_PASS_DCE_H__

#include <interfaces/middleend/pass.h>

namespace ME
{
    class DCEPass : public FunctionPass
    {
      public:
        DCEPass()  = default;
        ~DCEPass() override = default;

        void runOnFunction(Function& function) override;
    };

}  // namespace ME

#endif  // __MIDDLEEND_PASS_DCE_H__
