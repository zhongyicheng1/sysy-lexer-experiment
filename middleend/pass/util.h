#ifndef __MIDDLEEND_PASS_UTIL_H__
#define __MIDDLEEND_PASS_UTIL_H__

#include <unordered_map>

namespace ME
{
    class Function;
    class Operand;

    // 把一个 SSA 值在函数内所有指令中的使用替换为新的值。
    void replaceAllUsesInFunction(Function& function, Operand* oldValue, Operand* newValue);

    // 批量版本：一次遍历同时完成多组替换，避免对每个 load 结果都做一次全函数扫描。
    void replaceAllUsesInFunction(
        Function& function, const std::unordered_map<Operand*, Operand*>& replacements);

}  // namespace ME

#endif  // __MIDDLEEND_PASS_UTIL_H__
