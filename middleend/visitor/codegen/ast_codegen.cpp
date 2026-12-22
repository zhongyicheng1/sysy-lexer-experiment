#include <middleend/visitor/codegen/ast_codegen.h>
#include <debug.h>

namespace ME
{
    void ASTCodeGen::libFuncRegister(Module* m)
    {
        auto& decls = m->funcDecls;

        // int getint();
        decls.emplace_back(new FuncDeclInst(DataType::I32, "getint"));

        // int getch();
        decls.emplace_back(new FuncDeclInst(DataType::I32, "getch"));

        // int getarray(int a[]);
        decls.emplace_back(new FuncDeclInst(DataType::I32, "getarray", {DataType::PTR}));

        // float getfloat();
        decls.emplace_back(new FuncDeclInst(DataType::F32, "getfloat"));

        // int getfarray(float a[]);
        decls.emplace_back(new FuncDeclInst(DataType::I32, "getfarray", {DataType::PTR}));

        // void putint(int a);
        decls.emplace_back(new FuncDeclInst(DataType::VOID, "putint", {DataType::I32}));

        // void putch(int a);
        decls.emplace_back(new FuncDeclInst(DataType::VOID, "putch", {DataType::I32}));

        // void putarray(int n, int a[]);
        decls.emplace_back(new FuncDeclInst(DataType::VOID, "putarray", {DataType::I32, DataType::PTR}));

        // void putfloat(float a);
        decls.emplace_back(new FuncDeclInst(DataType::VOID, "putfloat", {DataType::F32}));

        // void putfarray(int n, float a[]);
        decls.emplace_back(new FuncDeclInst(DataType::VOID, "putfarray", {DataType::I32, DataType::PTR}));

        // void starttime(int lineno);
        decls.emplace_back(new FuncDeclInst(DataType::VOID, "_sysy_starttime", {DataType::I32}));

        // void stoptime(int lineno);
        decls.emplace_back(new FuncDeclInst(DataType::VOID, "_sysy_stoptime", {DataType::I32}));

        // llvm memset
        decls.emplace_back(new FuncDeclInst(
            DataType::VOID, "llvm.memset.p0.i32", {DataType::PTR, DataType::I8, DataType::I32, DataType::I1}));
    }

    void ASTCodeGen::emit(Instruction* inst)
    {
        if (!curBlock) { ERROR("No current block when emitting an instruction"); }

        // LLVM IR 要求基本块以终结指令结尾。若当前块已经以 ret/br 结束，
        // 后续指令放入一个新的不可达块，保证生成的 IR 结构合法。
        if (blockTerminated(curBlock))
        {
            Block* dead = createBlock("unreachable");
            curBlock    = dead;
        }
        curBlock->insertBack(inst);
    }

    void ASTCodeGen::emitAlloca(Instruction* inst)
    {
        // 局部变量的 alloca 统一放在函数入口块，避免循环体内的声明导致栈持续增长。
        if (!entryBlock)
        {
            emit(inst);
            return;
        }
        entryBlock->insertFront(inst);
    }

    bool ASTCodeGen::blockTerminated(Block* block)
    {
        return block && !block->insts.empty() && block->insts.back()->isTerminator();
    }

    void ASTCodeGen::terminateFunction()
    {
        if (!curFunc) return;

        DataType retType = curFunc->funcDef->retType;
        for (auto& [label, block] : curFunc->blocks)
        {
            (void)label;
            if (blockTerminated(block)) continue;

            if (retType == DataType::VOID) block->insertBack(new RetInst(DataType::VOID));
            else if (retType == DataType::F32) block->insertBack(new RetInst(DataType::F32, getImmeF32Operand(0.0f)));
            else block->insertBack(new RetInst(DataType::I32, getImmeI32Operand(0)));
        }
    }

    void ASTCodeGen::enterScope()
    {
        name2reg.enterScope();
        varScopes.emplace_back();
        constScopes.emplace_back();
        scopeLevel++;
    }

    void ASTCodeGen::exitScope()
    {
        name2reg.exitScope();
        ASSERT(!varScopes.empty() && !constScopes.empty());
        varScopes.pop_back();
        constScopes.pop_back();
        scopeLevel--;
    }

    void ASTCodeGen::addLocalVar(FE::Sym::Entry* entry, const FE::AST::VarAttr& attr, size_t ptrReg)
    {
        ASSERT(!varScopes.empty() && "Local variable declared outside a scope");
        name2reg.addSymbol(entry, ptrReg);
        varScopes.back()[entry] = attr;
        reg2attr[ptrReg]        = attr;
    }

    void ASTCodeGen::pushLoop(size_t breakLabel, size_t continueLabel)
    {
        loopStack.emplace_back(breakLabel, continueLabel);
    }

    void ASTCodeGen::popLoop()
    {
        ASSERT(!loopStack.empty() && "No loop to pop");
        loopStack.pop_back();
    }

    FE::AST::VarAttr* ASTCodeGen::lookupVar(FE::Sym::Entry* entry)
    {
        if (!entry) return nullptr;

        for (auto it = varScopes.rbegin(); it != varScopes.rend(); ++it)
        {
            auto found = it->find(entry);
            if (found != it->end()) return &found->second;
        }

        auto global = globalAttrs.find(entry);
        if (global != globalAttrs.end()) return &global->second;

        auto sym = glbSymbols.find(entry);
        if (sym != glbSymbols.end()) return const_cast<FE::AST::VarAttr*>(&sym->second);

        return nullptr;
    }

    FE::AST::FuncDeclStmt* ASTCodeGen::lookupFunc(FE::Sym::Entry* entry)
    {
        if (!entry) return nullptr;

        auto own = ownFuncDecls.find(entry);
        if (own != ownFuncDecls.end()) return own->second;

        auto decl = funcDecls.find(entry);
        if (decl != funcDecls.end()) return decl->second;

        return nullptr;
    }

    bool ASTCodeGen::isGlobalVar(FE::Sym::Entry* entry)
    {
        if (!entry) return false;

        // 局部作用域中的同名符号会遮蔽全局变量
        if (name2reg.getReg(entry) != static_cast<size_t>(-1)) return false;

        return globalAttrs.count(entry) != 0 || glbSymbols.count(entry) != 0;
    }

    DataType ASTCodeGen::elementType(const FE::AST::VarAttr& attr)
    {
        if (attr.type && attr.type->getTypeGroup() == FE::AST::TypeGroup::POINTER)
        {
            auto* ptrType = static_cast<FE::AST::PtrType*>(attr.type);
            return convert(ptrType->base);
        }
        return convert(attr.type);
    }

    DataType ASTCodeGen::paramType(FE::AST::ParamDeclarator* param)
    {
        if (!param) return DataType::I32;

        // SysY 中形参数组会退化为指向元素的指针 (也兼容 int a[N] 写法)
        if (param->dims && !param->dims->empty()) return DataType::PTR;
        return convert(param->type);
    }

    bool ASTCodeGen::getCallSignature(
        FE::Sym::Entry* entry, DataType& retType, std::vector<DataType>& paramTypes)
    {
        paramTypes.clear();
        if (!entry) return false;

        if (auto* decl = lookupFunc(entry))
        {
            retType = convert(decl->retType);
            if (decl->params)
            {
                for (auto* param : *decl->params) paramTypes.push_back(paramType(param));
            }
            return true;
        }

        const std::string& name = entry->getName();

        if (name == "getint" || name == "getch")
        {
            retType = DataType::I32;
            return true;
        }
        if (name == "getarray")
        {
            retType = DataType::I32;
            paramTypes.push_back(DataType::PTR);
            return true;
        }
        if (name == "getfloat")
        {
            retType = DataType::F32;
            return true;
        }
        if (name == "getfarray")
        {
            retType = DataType::I32;
            paramTypes.push_back(DataType::PTR);
            return true;
        }
        if (name == "putint" || name == "putch")
        {
            retType = DataType::VOID;
            paramTypes.push_back(DataType::I32);
            return true;
        }
        if (name == "putarray")
        {
            retType = DataType::VOID;
            paramTypes.push_back(DataType::I32);
            paramTypes.push_back(DataType::PTR);
            return true;
        }
        if (name == "putfloat")
        {
            retType = DataType::VOID;
            paramTypes.push_back(DataType::F32);
            return true;
        }
        if (name == "putfarray")
        {
            retType = DataType::VOID;
            paramTypes.push_back(DataType::I32);
            paramTypes.push_back(DataType::PTR);
            return true;
        }
        if (name == "_sysy_starttime" || name == "_sysy_stoptime")
        {
            retType = DataType::VOID;
            paramTypes.push_back(DataType::I32);
            return true;
        }
        // sylib.h 中的宏名称
        if (name == "starttime" || name == "stoptime")
        {
            retType = DataType::VOID;
            paramTypes.push_back(DataType::I32);
            return true;
        }
        if (name == "llvm.memset.p0.i32")
        {
            retType = DataType::VOID;
            paramTypes = {DataType::PTR, DataType::I8, DataType::I32, DataType::I1};
            return true;
        }

        return false;
    }

    size_t ASTCodeGen::operandReg(Operand* op)
    {
        if (!op) ERROR("Null operand when a register is required");
        if (op->getType() != OperandType::REG) ERROR("Operand is not a register");
        return static_cast<RegOperand*>(op)->regNum;
    }

    size_t ASTCodeGen::emitExpr(FE::AST::ExprNode& node, Module* m)
    {
        lastReg  = 0;
        lastType = DataType::UNK;
        apply(*this, node, m);
        return lastReg;
    }

    size_t ASTCodeGen::emitBool(FE::AST::ExprNode& node, Module* m)
    {
        size_t   reg  = emitExpr(node, m);
        DataType from = lastType == DataType::UNK ? typeOf(node) : lastType;

        reg = convertValue(from, DataType::I1, reg);
        lastReg  = reg;
        lastType = DataType::I1;
        return reg;
    }

    void ASTCodeGen::handleGlobalVarDecl(FE::AST::VarDeclStmt* decls, Module* m)
    {
        if (!decls || !decls->decl) return;

        FE::AST::VarDeclaration* decl = decls->decl;
        DataType                 base = convert(decl->type);
        if (!decl->decls) return;

        for (auto* declarator : *decl->decls)
        {
            if (!declarator) continue;

            auto* lval  = dynamic_cast<FE::AST::LeftValExpr*>(declarator->lval);
            auto* entry = lval ? lval->entry : nullptr;
            if (!entry) continue;

            FE::AST::VarAttr* found = lookupVar(entry);
            ASSERT(found && "Global variable attribute not collected");
            FE::AST::VarAttr attr = *found;

            // 如果语义检查器没有给出属性，则从声明语法中补齐维度信息
            if (attr.arrayDims.empty() && lval && lval->indices && !lval->indices->empty())
                attr.arrayDims = evalDims(lval->indices);

            const std::string& name = entry->getName();

            if (attr.arrayDims.empty())
            {
                FE::AST::VarValue value;
                bool              hasInit = false;

                if (!attr.initList.empty())
                {
                    value   = attr.initList[0];
                    hasInit = true;
                }
                else if (declarator->init)
                {
                    hasInit = evalScalarInitializer(declarator->init, base, value);
                }

                Operand* initOp = nullptr;
                if (hasInit)
                {
                    if (base == DataType::F32) initOp = getImmeF32Operand(value.getFloat());
                    else initOp = getImmeI32Operand(value.getInt());
                }

                m->globalVars.push_back(new GlbVarDeclInst(base, name, initOp));
            }
            else
            {
                size_t total = 1;
                for (int dim : attr.arrayDims)
                {
                    ASSERT(dim > 0 && "Array dimension must be positive");
                    total *= static_cast<size_t>(dim);
                }

                if (attr.initList.size() < total)
                {
                    FE::AST::VarValue zero =
                        (base == DataType::F32) ? FE::AST::VarValue(0.0f) : FE::AST::VarValue(0);
                    attr.initList.resize(total, zero);
                }

                if (declarator->init)
                {
                    // 语义检查器通常会填好 initList；若没有，则由 codegen 自行展开
                    bool needFlatten = true;
                    if (!attr.initList.empty() && !found->initList.empty()) needFlatten = false;
                    if (needFlatten)
                    {
                        attr.initList.assign(total, (base == DataType::F32) ? FE::AST::VarValue(0.0f)
                                                                            : FE::AST::VarValue(0));
                        flattenInitializer(declarator->init, attr.arrayDims, 0, 0, attr.initList, base);
                    }
                }

                m->globalVars.push_back(new GlbVarDeclInst(base, name, attr));
            }
        }
    }

    void ASTCodeGen::collectTopLevel(FE::AST::Root& node)
    {
        if (!node.getStmts()) return;

        for (auto* stmt : *node.getStmts())
        {
            if (!stmt) continue;

            if (auto* func = dynamic_cast<FE::AST::FuncDeclStmt*>(stmt))
            {
                ownFuncDecls[func->entry] = func;
                continue;
            }

            auto* varDeclStmt = dynamic_cast<FE::AST::VarDeclStmt*>(stmt);
            if (!varDeclStmt || !varDeclStmt->decl) continue;

            FE::AST::VarDeclaration* decl = varDeclStmt->decl;
            if (!decl->decls) continue;

            for (auto* declarator : *decl->decls)
            {
                if (!declarator) continue;
                auto* lval  = dynamic_cast<FE::AST::LeftValExpr*>(declarator->lval);
                auto* entry = lval ? lval->entry : nullptr;
                if (!entry) continue;

                FE::AST::VarAttr attr;
                auto             known = glbSymbols.find(entry);
                if (known != glbSymbols.end()) attr = known->second;
                else
                {
                    attr = FE::AST::VarAttr(decl->type, decl->isConstDecl, 0);
                    attr.arrayDims = evalDims(lval && lval->indices ? lval->indices : nullptr);
                }

                if (attr.arrayDims.empty() && lval && lval->indices && !lval->indices->empty())
                    attr.arrayDims = evalDims(lval->indices);

                globalAttrs[entry] = attr;

                if (!decl->isConstDecl) continue;

                if (!attr.initList.empty())
                {
                    FE::AST::VarValue value = attr.initList[0];
                    if (convert(decl->type) == DataType::F32) value = FE::AST::VarValue(value.getFloat());
                    else value = FE::AST::VarValue(value.getInt());
                    globalConsts[entry] = value;
                }
                else if (declarator->init)
                {
                    FE::AST::VarValue value;
                    if (evalScalarInitializer(declarator->init, convert(decl->type), value))
                        globalConsts[entry] = value;
                }
            }
        }
    }

    void ASTCodeGen::visit(FE::AST::Root& node, Module* m)
    {
        // 注册库函数
        libFuncRegister(m);

        // 先收集所有顶层声明，保证函数前向调用与全局变量信息可用
        collectTopLevel(node);

        if (!node.getStmts()) return;
        for (auto* stmt : *node.getStmts())
        {
            if (!stmt) continue;

            if (auto* varDecl = dynamic_cast<FE::AST::VarDeclStmt*>(stmt))
                handleGlobalVarDecl(varDecl, m);
            else
                apply(*this, *stmt, m);
        }
    }

    LoadInst* ASTCodeGen::createLoadInst(DataType t, Operand* ptr, size_t resReg)
    {
        return new LoadInst(t, ptr, getRegOperand(resReg));
    }

    StoreInst* ASTCodeGen::createStoreInst(DataType t, size_t valReg, Operand* ptr)
    {
        return new StoreInst(t, getRegOperand(valReg), ptr);
    }
    StoreInst* ASTCodeGen::createStoreInst(DataType t, Operand* val, Operand* ptr)
    {
        return new StoreInst(t, val, ptr);
    }

    ArithmeticInst* ASTCodeGen::createArithmeticI32Inst(Operator op, size_t lhsReg, size_t rhsReg, size_t resReg)
    {
        return new ArithmeticInst(
            op, DataType::I32, getRegOperand(lhsReg), getRegOperand(rhsReg), getRegOperand(resReg));
    }
    ArithmeticInst* ASTCodeGen::createArithmeticI32Inst_ImmeLeft(Operator op, int lhsVal, size_t rhsReg, size_t resReg)
    {
        return new ArithmeticInst(
            op, DataType::I32, getImmeI32Operand(lhsVal), getRegOperand(rhsReg), getRegOperand(resReg));
    }
    ArithmeticInst* ASTCodeGen::createArithmeticI32Inst_ImmeAll(Operator op, int lhsVal, int rhsVal, size_t resReg)
    {
        return new ArithmeticInst(
            op, DataType::I32, getImmeI32Operand(lhsVal), getImmeI32Operand(rhsVal), getRegOperand(resReg));
    }
    ArithmeticInst* ASTCodeGen::createArithmeticF32Inst(Operator op, size_t lhsReg, size_t rhsReg, size_t resReg)
    {
        return new ArithmeticInst(
            op, DataType::F32, getRegOperand(lhsReg), getRegOperand(rhsReg), getRegOperand(resReg));
    }
    ArithmeticInst* ASTCodeGen::createArithmeticF32Inst_ImmeLeft(
        Operator op, float lhsVal, size_t rhsReg, size_t resReg)
    {
        return new ArithmeticInst(
            op, DataType::F32, getImmeF32Operand(lhsVal), getRegOperand(rhsReg), getRegOperand(resReg));
    }
    ArithmeticInst* ASTCodeGen::createArithmeticF32Inst_ImmeAll(Operator op, float lhsVal, float rhsVal, size_t resReg)
    {
        return new ArithmeticInst(
            op, DataType::F32, getImmeF32Operand(lhsVal), getImmeF32Operand(rhsVal), getRegOperand(resReg));
    }

    IcmpInst* ASTCodeGen::createIcmpInst(ICmpOp cond, size_t lhsReg, size_t rhsReg, size_t resReg)
    {
        return new IcmpInst(DataType::I32, cond, getRegOperand(lhsReg), getRegOperand(rhsReg), getRegOperand(resReg));
    }
    IcmpInst* ASTCodeGen::createIcmpInst_ImmeRight(ICmpOp cond, size_t lhsReg, int rhsVal, size_t resReg)
    {
        return new IcmpInst(
            DataType::I32, cond, getRegOperand(lhsReg), getImmeI32Operand(rhsVal), getRegOperand(resReg));
    }
    FcmpInst* ASTCodeGen::createFcmpInst(FCmpOp cond, size_t lhsReg, size_t rhsReg, size_t resReg)
    {
        return new FcmpInst(DataType::F32, cond, getRegOperand(lhsReg), getRegOperand(rhsReg), getRegOperand(resReg));
    }
    FcmpInst* ASTCodeGen::createFcmpInst_ImmeRight(FCmpOp cond, size_t lhsReg, float rhsVal, size_t resReg)
    {
        return new FcmpInst(
            DataType::F32, cond, getRegOperand(lhsReg), getImmeF32Operand(rhsVal), getRegOperand(resReg));
    }

    FP2SIInst* ASTCodeGen::createFP2SIInst(size_t srcReg, size_t destReg)
    {
        return new FP2SIInst(getRegOperand(srcReg), getRegOperand(destReg));
    }
    SI2FPInst* ASTCodeGen::createSI2FPInst(size_t srcReg, size_t destReg)
    {
        return new SI2FPInst(getRegOperand(srcReg), getRegOperand(destReg));
    }
    ZextInst* ASTCodeGen::createZextInst(size_t srcReg, size_t destReg, size_t srcBits, size_t destBits)
    {
        ASSERT(srcBits == 1 && destBits == 32 && "Currently only support i1 to i32 zext");
        return new ZextInst(DataType::I1, DataType::I32, getRegOperand(srcReg), getRegOperand(destReg));
    }

    GEPInst* ASTCodeGen::createGEP_I32Inst(
        DataType t, Operand* ptr, std::vector<int> dims, std::vector<Operand*> is, size_t resReg)
    {
        return new GEPInst(t, DataType::I32, ptr, getRegOperand(resReg), dims, is);
    }

    CallInst* ASTCodeGen::createCallInst(DataType t, std::string funcName, CallInst::argList args, size_t resReg)
    {
        return new CallInst(t, funcName, args, getRegOperand(resReg));
    }
    CallInst* ASTCodeGen::createCallInst(DataType t, std::string funcName, CallInst::argList args)
    {
        return new CallInst(t, funcName, args);
    }
    CallInst* ASTCodeGen::createCallInst(DataType t, std::string funcName, size_t resReg)
    {
        return new CallInst(t, funcName, getRegOperand(resReg));
    }
    CallInst* ASTCodeGen::createCallInst(DataType t, std::string funcName) { return new CallInst(t, funcName); }

    RetInst* ASTCodeGen::createRetInst() { return new RetInst(DataType::VOID); }
    RetInst* ASTCodeGen::createRetInst(DataType t, size_t retReg) { return new RetInst(t, getRegOperand(retReg)); }
    RetInst* ASTCodeGen::createRetInst(int val) { return new RetInst(DataType::I32, getImmeI32Operand(val)); }
    RetInst* ASTCodeGen::createRetInst(float val) { return new RetInst(DataType::F32, getImmeF32Operand(val)); }

    BrCondInst* ASTCodeGen::createBranchInst(size_t condReg, size_t trueTar, size_t falseTar)
    {
        return new BrCondInst(getRegOperand(condReg), getLabelOperand(trueTar), getLabelOperand(falseTar));
    }
    BrUncondInst* ASTCodeGen::createBranchInst(size_t tar) { return new BrUncondInst(getLabelOperand(tar)); }

    AllocaInst* ASTCodeGen::createAllocaInst(DataType t, size_t ptrReg)
    {
        return new AllocaInst(t, getRegOperand(ptrReg));
    }
    AllocaInst* ASTCodeGen::createAllocaInst(DataType t, size_t ptrReg, std::vector<int> dims)
    {
        return new AllocaInst(t, getRegOperand(ptrReg), dims);
    }

    std::list<Instruction*> ASTCodeGen::createTypeConvertInst(DataType from, DataType to, size_t srcReg)
    {
        if (from == to) return {};
        ASSERT((from == DataType::I1) || (from == DataType::I32) || (from == DataType::F32));
        ASSERT((to == DataType::I1) || (to == DataType::I32) || (to == DataType::F32));

        std::list<Instruction*> insts;

        switch (from)
        {
            case DataType::I1:
            {
                switch (to)
                {
                    case DataType::I32:
                    {
                        size_t    destReg = getNewRegId();
                        ZextInst* zext    = createZextInst(srcReg, destReg, 1, 32);
                        insts.push_back(zext);
                        break;
                    }
                    case DataType::F32:
                    {
                        size_t    i32Reg = getNewRegId();
                        ZextInst* zext   = createZextInst(srcReg, i32Reg, 1, 32);
                        insts.push_back(zext);
                        size_t f32Reg = getNewRegId();
                        insts.push_back(createSI2FPInst(i32Reg, f32Reg));
                        break;
                    }
                    default: ERROR("Type conversion not supported");
                }
                break;
            }
            case DataType::I32:
            {
                switch (to)
                {
                    case DataType::I1:
                    {
                        size_t    destReg = getNewRegId();
                        IcmpInst* icmp    = createIcmpInst_ImmeRight(ICmpOp::NE, srcReg, 0, destReg);
                        insts.push_back(icmp);
                        break;
                    }
                    case DataType::F32:
                    {
                        size_t destReg = getNewRegId();
                        insts.push_back(createSI2FPInst(srcReg, destReg));
                        break;
                    }
                    default: ERROR("Type conversion not supported");
                }
                break;
            }
            case DataType::F32:
            {
                switch (to)
                {
                    case DataType::I1:
                    {
                        size_t    destReg = getNewRegId();
                        FcmpInst* fcmp    = createFcmpInst_ImmeRight(FCmpOp::ONE, srcReg, 0.0f, destReg);
                        insts.push_back(fcmp);
                        break;
                    }
                    case DataType::I32:
                    {
                        size_t destReg = getNewRegId();
                        insts.push_back(createFP2SIInst(srcReg, destReg));
                        break;
                    }
                    default: ERROR("Type conversion not supported");
                }
                break;
            }
            default: ERROR("Type conversion not supported");
        }

        return insts;
    }
}  // namespace ME
