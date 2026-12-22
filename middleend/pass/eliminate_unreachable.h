#ifndef __MIDDLEEND_PASS_ELIMINATE_UNREACHABLE_H__
#define __MIDDLEEND_PASS_ELIMINATE_UNREACHABLE_H__

#include <interfaces/middleend/pass.h>

namespace ME
{
    class EliminateUnreachablePass : public FunctionPass
    {
      public:
        EliminateUnreachablePass()  = default;
        ~EliminateUnreachablePass() override = default;

        void runOnFunction(Function& function) override;
    };

}  // namespace ME

#endif  // __MIDDLEEND_PASS_ELIMINATE_UNREACHABLE_H__
