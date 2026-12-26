#include <middleend/pass/util/use_def.h>

#include <algorithm>
#include <deque>

/*
 * use_def.cpp 提供 Lab4 各优化 Pass 共用的 use-def 基础工具：
 *   getInstructionOperands：取一条指令使用的操作数；
 *   buildUseMap：建立“值 -> 使用者”的反向表；
 *   replaceOperand / replaceAllUses：替换操作数；
 *   eraseInstructions：批量删除已经标记的指令；
 *   hasSideEffect：判断指令是否有副作用。
 * 这里只处理 SSA 值，不把 branch/phi 的 label 当作 SSA 操作数。
 */
namespace ME
{
    std::vector<Operand*> getInstructionOperands(Instruction* inst)//取一条指令的所有“使用操作数”
    {
        std::vector<Operand*> ops;//只收集 use，不收集 def。
 // 根据指令 opcode 分类；不同类型的指令使用的字段不同。
        switch (inst->opcode)
        {
            case Operator::LOAD:
            {
            // load 读取的是地址 ptr；
            // load 的结果 load->res 是定义，不是使用。
                auto* load = static_cast<LoadInst*>(inst);
                if (load->ptr) ops.push_back(load->ptr);
                break;
            }
            case Operator::STORE:
            {
                    // store 既使用要写入的值 val，也使用目标地址 ptr。
                auto* store = static_cast<StoreInst*>(inst);
                if (store->val) ops.push_back(store->val);
                if (store->ptr) ops.push_back(store->ptr);
                break;
            }
            case Operator::ADD:
            case Operator::SUB:
            case Operator::MUL:
            case Operator::DIV:
            case Operator::MOD:
            case Operator::FADD:
            case Operator::FSUB:
            case Operator::FMUL:
            case Operator::FDIV:
            case Operator::BITXOR:
            case Operator::BITAND:
            case Operator::SHL:
            case Operator::ASHR:
            case Operator::LSHR:
            {
                auto* arith = static_cast<ArithmeticInst*>(inst);
                if (arith->lhs) ops.push_back(arith->lhs);
                if (arith->rhs) ops.push_back(arith->rhs);
                break;          // 二元运算使用左右操作数；结果 res 是定义。
            }
            case Operator::ICMP:
            {       // 整数比较使用左右操作数；结果 res 是定义。
                auto* cmp = static_cast<IcmpInst*>(inst);
                if (cmp->lhs) ops.push_back(cmp->lhs);
                if (cmp->rhs) ops.push_back(cmp->rhs);
                break;
            }
            case Operator::FCMP:
            {  // 浮点比较使用左右操作数；结果 res 是定义。
                auto* cmp = static_cast<FcmpInst*>(inst);
                if (cmp->lhs) ops.push_back(cmp->lhs);
                if (cmp->rhs) ops.push_back(cmp->rhs);
                break;
            }
            case Operator::BR_COND:
            {
            // 条件跳转使用条件 cond；//标签是由cfg块的编号决定的，不是 SSA 值。
            // trueTar / falseTar 是 label，属于 CFG，不放入 SSA 操作数。只返回判断条件。是use，不是def。
                auto* br = static_cast<BrCondInst*>(inst);
                if (br->cond) ops.push_back(br->cond);
                break;
            }
            case Operator::BR_UNCOND:
            {
                            // 无条件跳转的 target 是 label，不是 SSA 值。
            // 所以这里不返回任何操作数。
                // target 是标签，不作为值使用
                break;
            }
            case Operator::RET:
            {
                  // ret 使用返回值 res；没有定义结果。ret 的 res 是 use，
                auto* ret = static_cast<RetInst*>(inst);
                if (ret->res) ops.push_back(ret->res);
                break;
            }
            case Operator::CALL:
            {
                // call 使用所有实参；函数名是字符串，不是 Operand。
                auto* call = static_cast<CallInst*>(inst);
                for (auto& [type, arg] : call->args)
                {
                    (void)type;
                    if (arg) ops.push_back(arg);
                }
                break;
            }
            case Operator::GETELEMENTPTR:
            {
                            // GEP 使用基地址和所有下标；
            // dims 是类型信息，不是操作数。
                auto* gep = static_cast<GEPInst*>(inst);
                if (gep->basePtr) ops.push_back(gep->basePtr);
                for (auto* idx : gep->idxs)
                    if (idx) ops.push_back(idx);
                break;
            }
            case Operator::PHI:
            {
                // phi 是 SSA 中“控制流汇合时选择值”的指令。因为ssa每个寄存器只能定义一次，而if-else  x 可能来自两条路径
                // %x = phi i32 [ 值1, 前驱1 ], [ 值2, 前驱2 ],每个进入这个块的前驱都要给一个 incoming。
                        // phi 使用所有 incoming 的值；
            // incoming 的 label 是前驱块标记，不放入 SSA 操作数。
                auto* phi = static_cast<PhiInst*>(inst);
                for (auto& [label, value] : phi->incomingVals)
                {
                    (void)label;
                    if (value) ops.push_back(value);
                }
                break;
            }//后面三条类型转换语句
            case Operator::ZEXT://bool转i32，记录结果
            {
                auto* zext = static_cast<ZextInst*>(inst);
                if (zext->src) ops.push_back(zext->src);
                break;
            }
            case Operator::SITOFP://i32转float，记录结果
            {
                auto* cvt = static_cast<SI2FPInst*>(inst);
                if (cvt->src) ops.push_back(cvt->src);
                break;
            }
            case Operator::FPTOSI://浮点转有符号整数；
            {
                auto* cvt = static_cast<FP2SIInst*>(inst);
                if (cvt->src) ops.push_back(cvt->src);
                break;
            }
            default: break;
        }

        // 返回这条指令收集到的所有 use 操作数。
        return ops;
    }

    void buildUseMap(Function& function, UseMap& uses)//建立“值 → 使用者”的反向表，把函数里所有指令的使用关系收集到uses中
    {
        // 每次重新构建都先清空，避免上一次的旧数据残留。
        uses.clear();
        // 遍历函数中的每一个基本块。
        for (auto& [blockId, block] : function.blocks)
        {
            (void)blockId;
            for (auto* inst : block->insts)// 遍历基本块中的每一条指令。
                for (auto* op : getInstructionOperands(inst)) uses[op].push_back(inst);//取出这条指令使用的所有操作数。把当前指令加入“使用 op 的指令列表”。
        }
    }

    static void replaceOperand(Instruction* inst, Operand* from, Operand* to)//修改一条指令内部的操作数字段。
    {// 目的：在一条指令内部，把所有使用 from 的操作数字段替换为 to。from：要替换掉的旧操作数；to：替换成的新操作数。
// 只替换操作数，不替换指令定义的结果，也不替换 label。
        switch (inst->opcode)
        {
            case Operator::LOAD:
            {
                // load 只替换地址 ptr；res 是定义结果，不在这里替换。
                auto* load = static_cast<LoadInst*>(inst);
                if (load->ptr == from) load->ptr = to;
                break;
            }
            case Operator::STORE:
            {
                // store 同时替换写入值 val 和地址 ptr。
                auto* store = static_cast<StoreInst*>(inst);
                if (store->val == from) store->val = to;
                if (store->ptr == from) store->ptr = to;
                break;
            }
            case Operator::ADD:
            case Operator::SUB:
            case Operator::MUL:
            case Operator::DIV:
            case Operator::MOD:
            case Operator::FADD:
            case Operator::FSUB:
            case Operator::FMUL:
            case Operator::FDIV:
            case Operator::BITXOR:
            case Operator::BITAND:
            case Operator::SHL:
            case Operator::ASHR:
            case Operator::LSHR:
            {
                // 二元算术指令替换左右操作数，不改结果 res。
                auto* arith = static_cast<ArithmeticInst*>(inst);
                if (arith->lhs == from) arith->lhs = to;
                if (arith->rhs == from) arith->rhs = to;
                break;
            }
            case Operator::ICMP:
            {
                // 整数比较替换左右操作数。
                auto* cmp = static_cast<IcmpInst*>(inst);
                if (cmp->lhs == from) cmp->lhs = to;
                if (cmp->rhs == from) cmp->rhs = to;
                break;
            }
            case Operator::FCMP:
            {
                // 浮点比较替换左右操作数。
                auto* cmp = static_cast<FcmpInst*>(inst);
                if (cmp->lhs == from) cmp->lhs = to;
                if (cmp->rhs == from) cmp->rhs = to;
                break;
            }
            case Operator::BR_COND:
            {
                // 条件跳转只替换条件 cond；true/false 目标是 label，不替换。
                auto* br = static_cast<BrCondInst*>(inst);
                if (br->cond == from) br->cond = to;
                break;
            }
            case Operator::RET:
            {
                // ret 替换返回值 res；ret 本身没有定义新的寄存器。
                auto* ret = static_cast<RetInst*>(inst);
                if (ret->res == from) ret->res = to;
                break;
            }
            case Operator::CALL:
            {
                // call 替换所有实参；函数名不是 SSA 值。
                auto* call = static_cast<CallInst*>(inst);
                for (auto& [type, arg] : call->args)
                {
                    (void)type;
                    if (arg == from) arg = to;
                }
                break;
            }
            case Operator::GETELEMENTPTR:
            {
                // GEP 替换基地址和所有下标。
                auto* gep = static_cast<GEPInst*>(inst);
                if (gep->basePtr == from) gep->basePtr = to;
                for (auto*& idx : gep->idxs)
                    if (idx == from) idx = to;
                break;
            }
            case Operator::PHI:
            {
                // phi 只替换 incoming 的值；incoming 的 label 是控制流标签，不替换。
                auto* phi = static_cast<PhiInst*>(inst);
                for (auto& [label, value] : phi->incomingVals)
                {
                    (void)label;
                    if (value == from) value = to;
                }
                break;
            }
            case Operator::ZEXT:
            {
                // 零扩展：只替换输入 src，结果 dest 是定义。
                auto* zext = static_cast<ZextInst*>(inst);
                if (zext->src == from) zext->src = to;
                break;
            }
            case Operator::SITOFP:
            {
                // 有符号整数转浮点：替换输入 src。
                auto* cvt = static_cast<SI2FPInst*>(inst);
                if (cvt->src == from) cvt->src = to;
                break;
            }
            case Operator::FPTOSI:
            {
                // 浮点转有符号整数：替换输入 src。
                auto* cvt = static_cast<FP2SIInst*>(inst);
                if (cvt->src == from) cvt->src = to;
                break;
            }
            default: break;
        }
    }

    // 目的：遍历整个函数，把所有使用 from 的位置替换成 to。
    // 只改操作数，不删除定义；原定义如果没人再用，后续可由 ADCE 删除。
    void replaceAllUses(Function& function, Operand* from, Operand* to)
    {
        //from：要替换掉的旧操作数；to：替换成的新操作数。
        //遍历整个函数，把所有使用 from 的地方，全部替换成 to。
        if (!from || !to || from == to) return;

        for (auto& [blockId, block] : function.blocks)
        {
            (void)blockId;
            for (auto* inst : block->insts) replaceOperand(inst, from, to);
        }
    }

    // 目的：批量删除 dead 集合中的指令。
    // 通过重建 kept 队列避免边遍历边删除导致 deque 迭代器失效。
    void eraseInstructions(Function& function, const std::set<Instruction*>& dead)
    {//批量删除已经标记为无用的指令
        // dead 中的指令必须已经不再被其它指令使用，否则会留下悬空操作数。
        // 没有要删的指令，直接返回。
        if (dead.empty()) return;
// 遍历函数中的每个基本块。
        for (auto& [blockId, block] : function.blocks)
        {
            (void)blockId;
            std::deque<Instruction*> kept;// 新建一个 kept，用来存放这个块中“不删除”的指令。
            for (auto* inst : block->insts)//遍历原基本块中的每条指令。
            {
                if (dead.count(inst))
                    delete inst; // 在 dead 集合中：真正释放这条指令对象。
                else
                    kept.push_back(inst); // 不在 dead 集合中：保留这条指令，加入 kept。
            }
            block->insts.swap(kept);        // 用 kept 替换原来的指令队列。
        // 原来的 deque 被换出，其中 dead 中的指令已经被 delete。
        }
    }

    // 目的：判断指令是否有可见副作用，供 ADCE 等 Pass 识别活跃根。
    bool hasSideEffect(Instruction* inst)
    {
        // 目的：判断一条指令是否有副作用。
// 有副作用的指令不能因为“结果没人用”就随便删除。
        switch (inst->opcode)
        {
            case Operator::STORE:
            case Operator::CALL:
            case Operator::RET:
            case Operator::BR_COND:
            case Operator::BR_UNCOND: return true; // store 修改内存，属于副作用。call 可能修改内存、做输入输出或其它可见操作，保守认为有副作用。
            // ret 是函数返回，影响控制流和返回值。条件跳转影响控制流。
            // 无条件跳转影响控制流。
                        // 其余指令默认视为无副作用：
            // 算术、比较、转换、GEP、alloca、phi、load 等。
            default: return false;
        }
    }
}  // namespace ME
