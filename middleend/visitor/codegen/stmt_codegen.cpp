#include <middleend/visitor/codegen/ast_codegen.h>

namespace ME
{
    void ASTCodeGen::visit(FE::AST::ExprStmt& node, Module* m)
    {
        if (!node.expr) return;
        apply(*this, *node.expr, m);
    }

    void ASTCodeGen::visit(FE::AST::FuncDeclStmt& node, Module* m)
    {
        if (!node.entry) return;

        DataType retType = convert(node.retType);
        if (retType == DataType::UNK) retType = DataType::I32;

        // 先创建 Function/FuncDefInst，再分配参数寄存器（getNewRegId 依赖 curFunc）
        auto*     funcDef = new FuncDefInst(retType, node.entry->getName());
        Function* func    = new Function(funcDef);
        m->functions.push_back(func);

        enterFunc(func);
        enterScope();

        entryBlock = createBlock("entry");
        enterBlock(entryBlock);

        if (node.params)
        {
            for (auto* param : *node.params)
            {
                if (!param || !param->entry) continue;

                DataType type     = paramType(param);
                bool     isPtr    = (type == DataType::PTR);
                size_t   argReg   = getNewRegId();
                size_t   slotReg  = getNewRegId();

                funcDef->argRegs.push_back({type, getRegOperand(argReg)});
                paramPtrTab[argReg] = isPtr;

                // 形参在入口块中拥有一个栈槽，后续读取与普通局部变量一致
                emitAlloca(createAllocaInst(type, slotReg));
                emit(createStoreInst(type, argReg, getRegOperand(slotReg)));

                FE::AST::VarAttr attr(param->type, false, scopeLevel);
                if (isPtr)
                {
                    // 数组形参退化为指向元素的指针；若声明为 int a[][N]，
                    // 则退化后指向 [N x int]，保留除第一维外的维度信息。
                    attr.type = FE::AST::TypeFactory::getPtrType(param->type);
                    attr.arrayDims.clear();
                    if (param->dims && param->dims->size() > 1)
                    {
                        std::vector<FE::AST::ExprNode*> subDims(
                            param->dims->begin() + 1, param->dims->end());
                        attr.arrayDims = evalDims(&subDims);
                    }
                }
                addLocalVar(param->entry, attr, slotReg);
            }
        }

        if (node.body) apply(*this, *node.body, m);

        terminateFunction();

        entryBlock = nullptr;
        exitBlock();
        exitFunc();
        exitScope();
    }

    void ASTCodeGen::visit(FE::AST::VarDeclStmt& node, Module* m)
    {
        if (!node.decl) return;

        if (!curFunc)
        {
            handleGlobalVarDecl(&node, m);
            return;
        }

        apply(*this, *node.decl, m);
    }

    void ASTCodeGen::visit(FE::AST::BlockStmt& node, Module* m)
    {
        enterScope();
        if (node.stmts)
        {
            for (auto* stmt : *node.stmts)
            {
                if (stmt) apply(*this, *stmt, m);
            }
        }
        exitScope();
    }

    void ASTCodeGen::visit(FE::AST::ReturnStmt& node, Module* m)
    {
        if (!curFunc) return;

        DataType retType = curFunc->funcDef->retType;

        if (node.retExpr)
        {
            size_t reg = emitExpr(*node.retExpr, m);
            if (retType == DataType::VOID)
            {
                insert(createRetInst());
                return;
            }

            DataType from = lastType == DataType::UNK ? typeOf(*node.retExpr) : lastType;
            reg           = convertValue(from, retType, reg);
            insert(new RetInst(retType, getRegOperand(reg)));
            return;
        }

        if (retType == DataType::VOID) insert(createRetInst());
        else if (retType == DataType::F32) insert(new RetInst(DataType::F32, getImmeF32Operand(0.0f)));
        else insert(new RetInst(DataType::I32, getImmeI32Operand(0)));
    }

    void ASTCodeGen::visit(FE::AST::WhileStmt& node, Module* m)
    {
        Block* condBlock = createBlock("while.cond");
        Block* bodyBlock = createBlock("while.body");
        Block* endBlock  = createBlock("while.end");

        insert(createBranchInst(condBlock->blockId));

        enterBlock(condBlock);
        if (node.cond)
        {
            size_t condReg = emitBool(*node.cond, m);
            insert(createBranchInst(condReg, bodyBlock->blockId, endBlock->blockId));
        }
        else
        {
            insert(createBranchInst(bodyBlock->blockId));
        }

        pushLoop(endBlock->blockId, condBlock->blockId);
        enterBlock(bodyBlock);
        if (node.body) apply(*this, *node.body, m);
        if (!blockTerminated(curBlock)) insert(createBranchInst(condBlock->blockId));
        popLoop();

        enterBlock(endBlock);
    }

    void ASTCodeGen::visit(FE::AST::IfStmt& node, Module* m)
    {
        Block* thenBlock = createBlock("if.then");
        Block* elseBlock = node.elseStmt ? createBlock("if.else") : nullptr;
        Block* endBlock  = createBlock("if.end");

        if (node.cond)
        {
            size_t condReg = emitBool(*node.cond, m);
            insert(createBranchInst(
                condReg, thenBlock->blockId, elseBlock ? elseBlock->blockId : endBlock->blockId));
        }
        else
        {
            insert(createBranchInst(elseBlock ? elseBlock->blockId : endBlock->blockId));
        }

        enterBlock(thenBlock);
        if (node.thenStmt) apply(*this, *node.thenStmt, m);
        if (!blockTerminated(curBlock)) insert(createBranchInst(endBlock->blockId));

        if (elseBlock)
        {
            enterBlock(elseBlock);
            if (node.elseStmt) apply(*this, *node.elseStmt, m);
            if (!blockTerminated(curBlock)) insert(createBranchInst(endBlock->blockId));
        }

        enterBlock(endBlock);
    }

    void ASTCodeGen::visit(FE::AST::BreakStmt& node, Module* m)
    {
        (void)node;
        (void)m;
        if (loopStack.empty()) ERROR("break statement outside a loop");
        insert(createBranchInst(loopStack.back().first));
    }

    void ASTCodeGen::visit(FE::AST::ContinueStmt& node, Module* m)
    {
        (void)node;
        (void)m;
        if (loopStack.empty()) ERROR("continue statement outside a loop");
        insert(createBranchInst(loopStack.back().second));
    }

    void ASTCodeGen::visit(FE::AST::ForStmt& node, Module* m)
    {
        enterScope();

        if (node.init) apply(*this, *node.init, m);

        Block* condBlock = createBlock("for.cond");
        Block* bodyBlock = createBlock("for.body");
        Block* stepBlock = createBlock("for.step");
        Block* endBlock  = createBlock("for.end");

        insert(createBranchInst(condBlock->blockId));

        enterBlock(condBlock);
        if (node.cond)
        {
            size_t condReg = emitBool(*node.cond, m);
            insert(createBranchInst(condReg, bodyBlock->blockId, endBlock->blockId));
        }
        else
        {
            insert(createBranchInst(bodyBlock->blockId));
        }

        pushLoop(endBlock->blockId, stepBlock->blockId);
        enterBlock(bodyBlock);
        if (node.body) apply(*this, *node.body, m);
        if (!blockTerminated(curBlock)) insert(createBranchInst(stepBlock->blockId));
        popLoop();

        enterBlock(stepBlock);
        if (node.step)
        {
            emitExpr(*node.step, m);
        }
        if (!blockTerminated(curBlock)) insert(createBranchInst(condBlock->blockId));

        enterBlock(endBlock);
        exitScope();
    }
}  // namespace ME
