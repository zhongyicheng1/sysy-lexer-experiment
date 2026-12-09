#include <middleend/visitor/codegen/ast_codegen.h>

namespace ME
{
    // 当前基本块是否已经有终结指令（ret / br）。
    // 用于：补 ret、块内提前停止、连边前判断。
    bool ASTCodeGen::terminated() const
    {
        if (curBlock->insts.empty()) return false;
        auto op = curBlock->insts.back()->opcode;
        return op == Operator::RET || op == Operator::BR_COND || op == Operator::BR_UNCOND;
    }

    // 把 reg 从 from 类型转换成 to 类型，返回转换结果所在的寄存器。
    size_t ASTCodeGen::castReg(DataType from, DataType to, size_t reg)
    {
        // ① 类型相同：不用转，直接用原寄存器
        if (from == to) return reg;
        // ② 生成转换指令并插入当前块
        for (auto* inst : createTypeConvertInst(from, to, reg)) insert(inst);
        // ③ 转换结果在最后分配的寄存器里
        return getMaxReg();
    }

    // 表达式语句：生成表达式即可，结果丢弃。
    void ASTCodeGen::visit(FE::AST::ExprStmt& node, Module* m)
    {
        if (node.expr) apply(*this, *node.expr, m);
    }

    // 函数定义：建函数、入口块、形参落地、生成函数体、补 ret。
    void ASTCodeGen::visit(FE::AST::FuncDeclStmt& node, Module* m)
    {
        // 张量返回值在 IR 层用 ptr 表示（指向元素首地址）
        bool tensorRet = node.retType && node.retType->getTypeGroup() == FE::AST::TypeGroup::TENSOR;
        auto ret = tensorRet ? DataType::PTR : convert(node.retType);

        // 创建函数定义指令 define <ret> @name(...)，并挂到模块上
        auto* def  = new FuncDefInst(ret, node.entry->getName());
        auto* func = new Function(def);
        m->functions.push_back(func);

        // 进入函数，创建入口基本块 Block0
        enterFunc(func);
        enterBlock(createBlock());
        name2reg.enterScope();  // 函数作用域

        // 清空上一个函数残留的状态
        reg2attr.clear();
        paramPtrTab.clear();
        lval2ptr.clear();

        // 第一遍：登记形参类型，构造函数签名
        if (node.params)
        {
            size_t index = 0;
            for (auto* param : *node.params)
            {
                bool tensorParam = param->type && param->type->getTypeGroup() == FE::AST::TypeGroup::TENSOR;
                def->argRegs.emplace_back(
                    tensorParam ? DataType::PTR : convert(param->attr.val.value.type), getRegOperand(index++));
            }
            // 形参占 0..n-1，动态分配从 n 开始
            if (index) func->setMaxReg(index - 1);

            // 第二遍：让形参“落地”
            index = 0;
            for (auto* param : *node.params)
            {
                auto type = def->argRegs[index].first;
                FE::AST::VarAttr attr(param->type, false, 0);
                bool tensorParam = param->type && param->type->getTypeGroup() == FE::AST::TypeGroup::TENSOR;
                attr.isTensor    = tensorParam;
                attr.isTensorParam = tensorParam;

                size_t reg = index;
                if (type == DataType::PTR)
                {
                    // 数组/张量形参：传进来就是地址，直接当变量地址用
                    paramPtrTab[reg] = true;
                    for (size_t i = 1; i < param->dims->size(); ++i)
                        attr.arrayDims.push_back((*param->dims)[i]->attr.val.getInt());
                }
                else
                {
                    // 标量形参：按值传递，复制到自己的栈槽
                    reg = getNewRegId();
                    insert(createAllocaInst(type, reg));
                    insert(createStoreInst(type, index, getRegOperand(reg)));
                }
                reg2attr[reg] = attr;
                name2reg.addSymbol(param->entry, reg);
                ++index;
            }
        }

        // 生成函数体；BlockStmt 自己管理作用域
        if (node.body) apply(*this, *node.body, m);

        // 补 ret：LLVM 要求每个基本块都以 ret/br 结尾
        for (auto& [label, block] : func->blocks)
        {
            enterBlock(block);
            if (terminated()) continue;
            if (ret == DataType::VOID) insert(createRetInst());
            else if (ret == DataType::F32) insert(createRetInst(0.0f));
            else if (ret == DataType::PTR)
            {
                // 张量函数：用一块哑内存的地址兜底
                size_t r = getNewRegId();
                func->getBlock(0)->insertFront(createAllocaInst(DataType::I32, r));
                insert(new RetInst(DataType::PTR, getRegOperand(r)));
            }
            else insert(createRetInst(0));
        }

        name2reg.exitScope();
        exitBlock();
        exitFunc();
    }

    // 声明语句：真正的 alloca/初始化在 VarDeclaration 里。
    void ASTCodeGen::visit(FE::AST::VarDeclStmt& node, Module* m)
    {
        if (node.decl) apply(*this, *node.decl, m);
    }

    // 语句块：作用域进出 + 顺序生成 + 已终结就停止。
    void ASTCodeGen::visit(FE::AST::BlockStmt& node, Module* m)
    {
        name2reg.enterScope();

        if (node.stmts)
            for (auto* stmt : *node.stmts)
            {
                // 当前块已经 ret/br，后面的语句不可达，不再生成
                if (terminated()) break;
                if (stmt) apply(*this, *stmt, m);
            }

        name2reg.exitScope();
    }

    // return：算返回值、转类型、发 ret；张量返回 ptr。
    void ASTCodeGen::visit(FE::AST::ReturnStmt& node, Module* m)
    {
        if (!node.retExpr)
        {
            insert(createRetInst());  // ret void
            return;
        }
        apply(*this, *node.retExpr, m);

        auto type = curFunc->funcDef->retType;
        // 张量：结果在 tensorVals 里存的是首地址，直接 ret ptr
        if (type == DataType::PTR)
        {
            auto it = tensorVals.find(node.retExpr);
            if (it != tensorVals.end())
            {
                insert(new RetInst(DataType::PTR, it->second));
                return;
            }
        }
        // 标量：转换成函数返回类型再 ret
        insert(createRetInst(type, castReg(convert(node.retExpr->attr.val.value.type), type, getMaxReg())));
    }

    // while：cond -> body -> cond；false -> end。
    void ASTCodeGen::visit(FE::AST::WhileStmt& node, Module* m)
    {
        auto* cond = createBlock();
        auto* body = createBlock();
        auto* end  = createBlock();

        // 进入循环：当前块跳到 cond
        insert(createBranchInst(cond->blockId));

        // 条件块：算条件、转 i1、真跳 body 假跳 end
        enterBlock(cond);
        apply(*this, *node.cond, m);
        auto test = castReg(convert(node.cond->attr.val.value.type), DataType::I1, getMaxReg());
        insert(createBranchInst(test, body->blockId, end->blockId));

        // 循环体：continue -> cond，break -> end
        enterBlock(body);
        loopTargets.emplace_back(cond->blockId, end->blockId);
        if (node.body) apply(*this, *node.body, m);
        loopTargets.pop_back();

        // 回边：body 末尾跳回 cond
        if (!terminated()) insert(createBranchInst(cond->blockId));

        // 后续语句从 end 继续
        enterBlock(end);
    }

    // if：cond -> then/else -> end。
    void ASTCodeGen::visit(FE::AST::IfStmt& node, Module* m)
    {
        // 条件在当前块里算，并转成 i1
        apply(*this, *node.cond, m);
        auto test = castReg(convert(node.cond->attr.val.value.type), DataType::I1, getMaxReg());

        // then 一定有；else 可选；end 是汇合点
        auto* yes = createBlock();
        auto* no  = node.elseStmt ? createBlock() : nullptr;
        auto* end = createBlock();

        // 有 else 真跳 yes 假跳 no；没有 else 假直接跳 end
        insert(createBranchInst(test, yes->blockId, no ? no->blockId : end->blockId));

        // then 分支
        enterBlock(yes);
        if (node.thenStmt) apply(*this, *node.thenStmt, m);
        if (!terminated()) insert(createBranchInst(end->blockId));

        // else 分支
        if (no)
        {
            enterBlock(no);
            apply(*this, *node.elseStmt, m);
            if (!terminated()) insert(createBranchInst(end->blockId));
        }

        // 后续语句从 end 继续
        enterBlock(end);
    }

    // break：跳到当前最内层循环的结束块。
    void ASTCodeGen::visit(FE::AST::BreakStmt&, Module*)
    {
        insert(createBranchInst(loopTargets.back().second));
    }

    // continue：跳到下一轮（while -> cond，for -> step）。
    void ASTCodeGen::visit(FE::AST::ContinueStmt&, Module*)
    {
        insert(createBranchInst(loopTargets.back().first));
    }

    // for：init -> cond -> body -> step -> cond。
    void ASTCodeGen::visit(FE::AST::ForStmt& node, Module* m)
    {
        // for 自带作用域：init 里声明的变量不泄漏到循环外
        name2reg.enterScope();

        // init 直接在当前块生成
        if (node.init) apply(*this, *node.init, m);

        auto* cond = createBlock();
        auto* body = createBlock();
        auto* step = createBlock();
        auto* end  = createBlock();

        // 进入循环：当前块跳到 cond
        insert(createBranchInst(cond->blockId));

        // 条件块；for(;;) 没有条件时直接进 body
        enterBlock(cond);
        if (node.cond)
        {
            apply(*this, *node.cond, m);
            auto test = castReg(convert(node.cond->attr.val.value.type), DataType::I1, getMaxReg());
            insert(createBranchInst(test, body->blockId, end->blockId));
        }
        else insert(createBranchInst(body->blockId));

        // 循环体：continue -> step，break -> end
        enterBlock(body);
        loopTargets.emplace_back(step->blockId, end->blockId);
        if (node.body) apply(*this, *node.body, m);
        loopTargets.pop_back();
        if (!terminated()) insert(createBranchInst(step->blockId));

        // step 块：执行步进，再跳回 cond
        enterBlock(step);
        if (node.step) apply(*this, *node.step, m);
        insert(createBranchInst(cond->blockId));

        // 后续语句从 end 继续
        enterBlock(end);
        name2reg.exitScope();
    }
}  // namespace ME
