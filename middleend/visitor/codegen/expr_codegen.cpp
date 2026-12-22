#include <middleend/visitor/codegen/ast_codegen.h>

namespace ME
{
    Operand* ASTCodeGen::lvaluePtr(FE::AST::LeftValExpr& node, Module* m)
    {
        if (!node.entry) return nullptr;

        FE::AST::VarAttr* attr = lookupVar(node.entry);
        DataType          base = attr ? elementType(*attr) : DataType::I32;
        if (base == DataType::UNK || base == DataType::VOID || base == DataType::PTR) base = DataType::I32;

        bool     global  = isGlobalVar(node.entry);
        bool     pointerBase = !global && attr && attr->type &&
                           attr->type->getTypeGroup() == FE::AST::TypeGroup::POINTER;
        Operand* basePtr = nullptr;
        std::vector<int> dims;

        if (global)
        {
            basePtr = getGlobalOperand(node.entry->getName());
            if (attr) dims = attr->arrayDims;
        }
        else
        {
            size_t reg = name2reg.getReg(node.entry);
            if (reg == static_cast<size_t>(-1))
            {
                // 未在当前作用域找到时退回到全局符号
                basePtr = getGlobalOperand(node.entry->getName());
                if (attr) dims = attr->arrayDims;
            }
            else
            {
                basePtr = getRegOperand(reg);
                if (attr) dims = attr->arrayDims;
            }
        }

        if (!node.indices || node.indices->empty()) return basePtr;

        // 指针形参本身存放在栈槽中，取下标前必须先 load 出真正的数组基址
        if (!global && attr && attr->type && attr->type->getTypeGroup() == FE::AST::TypeGroup::POINTER)
        {
            size_t loaded = getNewRegId();
            emit(new LoadInst(DataType::PTR, basePtr, getRegOperand(loaded)));
            basePtr = getRegOperand(loaded);
        }

        std::vector<Operand*> indices;
        for (auto* index : *node.indices)
        {
            if (!index) continue;
            size_t reg = emitExpr(*index, m);
            DataType type = lastType == DataType::UNK ? typeOf(*index) : lastType;
            reg = convertValue(type, DataType::I32, reg);
            indices.push_back(getRegOperand(reg));
        }

        if (!dims.empty() && !pointerBase)
        {
            // 数组 GEP 需要先索引到数组本身
            indices.insert(indices.begin(), getImmeI32Operand(0));
            if (indices.size() > dims.size() + 1) indices.resize(dims.size() + 1);
        }
        else if (pointerBase && !dims.empty())
        {
            if (indices.size() > dims.size() + 1) indices.resize(dims.size() + 1);
        }

        size_t resReg = getNewRegId();
        emit(new GEPInst(base, DataType::I32, basePtr, getRegOperand(resReg), dims, indices));
        return getRegOperand(resReg);
    }

    void ASTCodeGen::visit(FE::AST::LeftValExpr& node, Module* m)
    {
        Operand*    ptr  = lvaluePtr(node, m);
        DataType    type = typeOfLValue(node);
        bool        hasIndex = node.indices && !node.indices->empty();
        FE::AST::VarAttr* attr = lookupVar(node.entry);

        if (!ptr)
        {
            lastReg  = 0;
            lastType = type;
            return;
        }

        lval2ptr[&node] = ptr;

        if (type == DataType::PTR)
        {
            if (hasIndex)
            {
                // 部分下标或数组元素地址，ptr 已经是一个指针值
                if (ptr->getType() == OperandType::REG)
                {
                    lastReg  = operandReg(ptr);
                    lastType = DataType::PTR;
                    return;
                }
            }
            else if (attr && attr->type && attr->type->getTypeGroup() == FE::AST::TypeGroup::POINTER)
            {
                // 指针形参本身：从它的栈槽中读取出指针值
                size_t reg = getNewRegId();
                emit(new LoadInst(DataType::PTR, ptr, getRegOperand(reg)));
                lastReg  = reg;
                lastType = DataType::PTR;
                return;
            }
            else
            {
                // 数组整体退化为首元素指针
                if (ptr->getType() == OperandType::REG)
                {
                    lastReg  = operandReg(ptr);
                    lastType = DataType::PTR;
                    return;
                }
            }

            // 全局数组没有对应的寄存器，用常量 0 下标的 GEP 物化指针
            std::vector<int>      dims = attr ? attr->arrayDims : std::vector<int>();
            std::vector<Operand*> indices;
            indices.push_back(getImmeI32Operand(0));
            if (!dims.empty()) indices.push_back(getImmeI32Operand(0));

            DataType base = attr ? elementType(*attr) : DataType::I32;
            if (base == DataType::UNK || base == DataType::VOID || base == DataType::PTR) base = DataType::I32;

            size_t reg = getNewRegId();
            emit(new GEPInst(base, DataType::I32, ptr, getRegOperand(reg), dims, indices));
            lastReg  = reg;
            lastType = DataType::PTR;
            return;
        }

        // 普通标量或已完成全部下标的数组元素
        size_t reg = getNewRegId();
        emit(createLoadInst(type, ptr, reg));
        lastReg  = reg;
        lastType = type;
    }

    void ASTCodeGen::visit(FE::AST::LiteralExpr& node, Module* m)
    {
        (void)m;

        size_t reg = getNewRegId();
        switch (node.literal.type->getBaseType())
        {
            case FE::AST::Type_t::INT:
            case FE::AST::Type_t::LL:  // treat as I32
            {
                int             val  = node.literal.getInt();
                ArithmeticInst* inst = createArithmeticI32Inst_ImmeAll(Operator::ADD, val, 0, reg);  // reg = val + 0
                insert(inst);
                lastType = DataType::I32;
                break;
            }
            case FE::AST::Type_t::FLOAT:
            {
                float           val  = node.literal.getFloat();
                ArithmeticInst* inst = createArithmeticF32Inst_ImmeAll(Operator::FADD, val, 0, reg);  // reg = val + 0
                insert(inst);
                lastType = DataType::F32;
                break;
            }
            case FE::AST::Type_t::BOOL:
            {
                int             val  = node.literal.getBool() ? 1 : 0;
                ArithmeticInst* inst = createArithmeticI32Inst_ImmeAll(Operator::ADD, val, 0, reg);
                insert(inst);
                lastType = DataType::I32;
                break;
            }
            default: ERROR("Unsupported literal type");
        }
        lastReg = reg;
    }

    void ASTCodeGen::visit(FE::AST::UnaryExpr& node, Module* m)
    {
        if (!node.expr) return;

        handleUnaryCalc(*node.expr, node.op, curBlock, m);
        lastType = typeOf(node);
    }

    void ASTCodeGen::handleAssign(FE::AST::LeftValExpr& lhs, FE::AST::ExprNode& rhs, Module* m)
    {
        DataType target = typeOfLValue(lhs);
        if (target == DataType::UNK || target == DataType::VOID) target = DataType::I32;

        // 数组整体不可赋值；只有元素/标量/指针形参可赋值
        FE::AST::VarAttr* attr = lookupVar(lhs.entry);
        if (attr && !attr->arrayDims.empty() && (!lhs.indices || lhs.indices->empty()))
            ERROR("Cannot assign to an array");

        size_t   rhsReg = emitExpr(rhs, m);
        DataType from   = lastType == DataType::UNK ? typeOf(rhs) : lastType;
        rhsReg          = convertValue(from, target, rhsReg);

        Operand* ptr = lvaluePtr(lhs, m);
        if (!ptr) ERROR("Invalid assignment target");

        emit(createStoreInst(target, rhsReg, ptr));
        lastReg  = rhsReg;
        lastType = target;
    }

    void ASTCodeGen::handleLogicalAnd(
        FE::AST::BinaryExpr& node, FE::AST::ExprNode& lhs, FE::AST::ExprNode& rhs, Module* m)
    {
        (void)node;

        size_t tmpReg = getNewRegId();
        emitAlloca(createAllocaInst(DataType::I1, tmpReg));

        size_t lhsReg = emitBool(lhs, m);

        Block* rhsBlock   = createBlock("and.rhs");
        Block* shortBlock = createBlock("and.short");
        Block* endBlock   = createBlock("and.end");

        insert(createBranchInst(lhsReg, rhsBlock->blockId, shortBlock->blockId));

        enterBlock(shortBlock);
        emit(createStoreInst(DataType::I1, getImmeI32Operand(0), getRegOperand(tmpReg)));
        insert(createBranchInst(endBlock->blockId));

        enterBlock(rhsBlock);
        size_t rhsReg = emitBool(rhs, m);
        emit(createStoreInst(DataType::I1, rhsReg, getRegOperand(tmpReg)));
        insert(createBranchInst(endBlock->blockId));

        enterBlock(endBlock);
        size_t resReg = getNewRegId();
        emit(createLoadInst(DataType::I1, getRegOperand(tmpReg), resReg));
        lastReg  = resReg;
        lastType = DataType::I1;
    }

    void ASTCodeGen::handleLogicalOr(
        FE::AST::BinaryExpr& node, FE::AST::ExprNode& lhs, FE::AST::ExprNode& rhs, Module* m)
    {
        (void)node;

        size_t tmpReg = getNewRegId();
        emitAlloca(createAllocaInst(DataType::I1, tmpReg));

        size_t lhsReg = emitBool(lhs, m);

        Block* rhsBlock   = createBlock("or.rhs");
        Block* shortBlock = createBlock("or.short");
        Block* endBlock   = createBlock("or.end");

        insert(createBranchInst(lhsReg, shortBlock->blockId, rhsBlock->blockId));

        enterBlock(shortBlock);
        emit(createStoreInst(DataType::I1, getImmeI32Operand(1), getRegOperand(tmpReg)));
        insert(createBranchInst(endBlock->blockId));

        enterBlock(rhsBlock);
        size_t rhsReg = emitBool(rhs, m);
        emit(createStoreInst(DataType::I1, rhsReg, getRegOperand(tmpReg)));
        insert(createBranchInst(endBlock->blockId));

        enterBlock(endBlock);
        size_t resReg = getNewRegId();
        emit(createLoadInst(DataType::I1, getRegOperand(tmpReg), resReg));
        lastReg  = resReg;
        lastType = DataType::I1;
    }

    void ASTCodeGen::visit(FE::AST::BinaryExpr& node, Module* m)
    {
        if (!node.lhs || !node.rhs) return;

        switch (node.op)
        {
            case FE::AST::Operator::ASSIGN:
            {
                auto* lhs = dynamic_cast<FE::AST::LeftValExpr*>(node.lhs);
                if (!lhs) ERROR("Left operand of assignment is not an lvalue");
                handleAssign(*lhs, *node.rhs, m);
                lastType = typeOf(*node.lhs);
                return;
            }
            case FE::AST::Operator::AND:
                handleLogicalAnd(node, *node.lhs, *node.rhs, m);
                lastType = DataType::I1;
                return;
            case FE::AST::Operator::OR:
                handleLogicalOr(node, *node.lhs, *node.rhs, m);
                lastType = DataType::I1;
                return;
            default: break;
        }

        handleBinaryCalc(*node.lhs, *node.rhs, node.op, curBlock, m);
        lastType = typeOf(node);
    }

    void ASTCodeGen::visit(FE::AST::CallExpr& node, Module* m)
    {
        std::string name = node.func ? node.func->getName() : std::string();

        // SysY 的 starttime()/stoptime() 是 sylib.h 中的宏：
        // 实际调用 _sysy_starttime(__LINE__) / _sysy_stoptime(__LINE__)
        if (name == "starttime" || name == "stoptime")
        {
            CallInst::argList args;
            args.push_back({DataType::I32, getImmeI32Operand(node.line_num)});
            emit(createCallInst(DataType::VOID,
                name == "starttime" ? "_sysy_starttime" : "_sysy_stoptime", args));
            lastReg  = 0;
            lastType = DataType::VOID;
            return;
        }

        DataType              retType = DataType::I32;
        std::vector<DataType> paramTypes;
        bool                  known = getCallSignature(node.func, retType, paramTypes);

        CallInst::argList args;
        if (node.args)
        {
            for (size_t i = 0; i < node.args->size(); ++i)
            {
                FE::AST::ExprNode* arg = (*node.args)[i];
                if (!arg) continue;

                DataType expected = (known && i < paramTypes.size()) ? paramTypes[i] : typeOf(*arg);
                size_t   reg      = 0;

                if (expected == DataType::PTR) { reg = emitPointer(*arg, m); }
                else
                {
                    reg           = emitExpr(*arg, m);
                    DataType from = lastType == DataType::UNK ? typeOf(*arg) : lastType;
                    reg           = convertValue(from, expected, reg);
                }

                args.push_back({expected, getRegOperand(reg)});
            }
        }

        if (retType == DataType::VOID)
        {
            emit(createCallInst(DataType::VOID, name, args));
            lastReg  = 0;
            lastType = DataType::VOID;
            return;
        }

        size_t resReg = getNewRegId();
        emit(createCallInst(retType, name, args, resReg));
        lastReg  = resReg;
        lastType = retType;
    }

    void ASTCodeGen::visit(FE::AST::CommaExpr& node, Module* m)
    {
        size_t   result = 0;
        DataType type   = DataType::I32;

        if (node.exprs)
        {
            for (auto* expr : *node.exprs)
            {
                if (!expr) continue;
                result = emitExpr(*expr, m);
                type   = lastType;
            }
        }

        if (result == 0)
        {
            result = getNewRegId();
            insert(createArithmeticI32Inst_ImmeAll(Operator::ADD, 0, 0, result));
            type = DataType::I32;
        }

        lastReg  = result;
        lastType = type;
    }

    size_t ASTCodeGen::emitPointer(FE::AST::ExprNode& node, Module* m)
    {
        if (auto* lval = dynamic_cast<FE::AST::LeftValExpr*>(&node))
        {
            FE::AST::VarAttr* attr    = lookupVar(lval->entry);
            bool              hasIndex = lval->indices && !lval->indices->empty();

            if (attr && attr->type && attr->type->getTypeGroup() == FE::AST::TypeGroup::POINTER && !hasIndex)
            {
                // 指针形参本身：从栈槽中 load 出指针值
                apply(*this, *lval, m);
                lastType = DataType::PTR;
                return lastReg;
            }

            if (attr && (!attr->arrayDims.empty() || hasIndex))
            {
                Operand* ptr = lvaluePtr(*lval, m);
                if (ptr && ptr->getType() == OperandType::REG)
                {
                    lastReg  = operandReg(ptr);
                    lastType = DataType::PTR;
                    return lastReg;
                }

                // 全局数组：物化首元素指针
                std::vector<int>      dims = attr->arrayDims;
                std::vector<Operand*> indices;
                indices.push_back(getImmeI32Operand(0));
                if (!dims.empty()) indices.push_back(getImmeI32Operand(0));

                DataType base = elementType(*attr);
                if (base == DataType::UNK || base == DataType::VOID || base == DataType::PTR) base = DataType::I32;

                size_t reg = getNewRegId();
                emit(new GEPInst(base, DataType::I32, ptr, getRegOperand(reg), dims, indices));
                lastReg  = reg;
                lastType = DataType::PTR;
                return reg;
            }
        }

        size_t reg = emitExpr(node, m);
        if (lastType != DataType::PTR) lastType = DataType::PTR;
        return reg;
    }
}  // namespace ME
