#ifndef __MIDDLEEND_PASS_UTIL_USE_DEF_H__
#define __MIDDLEEND_PASS_UTIL_USE_DEF_H__

#include <middleend/module/ir_function.h>
#include <middleend/module/ir_instruction.h>
#include <middleend/module/ir_operand.h>

#include <map>
#include <set>
#include <vector>

namespace ME
{
    // 操作数 -> 使用它的指令列表
    using UseMap = std::map<Operand*, std::vector<Instruction*>>;

    // 收集指令真正“使用”的操作数（不含指令定义的结果、标签目标）
    std::vector<Operand*> getInstructionOperands(Instruction* inst);

    // 遍历函数，建立 use 表
    void buildUseMap(Function& function, UseMap& uses);

    // 把函数中所有对 from 的使用替换为 to
    void replaceAllUses(Function& function, Operand* from, Operand* to);

    // 批量删除指令：重建每个基本块的 deque，避免遍历中删除
    void eraseInstructions(Function& function, const std::set<Instruction*>& dead);

    // 指令是否有副作用（保守判断）
    bool hasSideEffect(Instruction* inst);
}  // namespace ME

#endif  // __MIDDLEEND_PASS_UTIL_USE_DEF_H__
