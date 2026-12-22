#include <middleend/visitor/codegen/ast_codegen.h>
#include <debug.h>
#include <functional>

namespace ME
{
    bool ASTCodeGen::evalScalarInitializer(FE::AST::InitDecl* init, DataType type, FE::AST::VarValue& value)
    {
        std::function<bool(FE::AST::InitDecl*, FE::AST::VarValue&)> findFirst;
        findFirst = [&](FE::AST::InitDecl* decl, FE::AST::VarValue& result) -> bool {
            if (!decl) return false;
            if (auto* single = dynamic_cast<FE::AST::Initializer*>(decl))
                return single->init_val && evalConst(*single->init_val, result);
            if (auto* list = dynamic_cast<FE::AST::InitializerList*>(decl))
            {
                if (!list->init_list) return false;
                for (auto* child : *list->init_list)
                {
                    if (findFirst(child, result)) return true;
                }
            }
            return false;
        };

        FE::AST::VarValue result;
        if (!findFirst(init, result)) return false;

        // 常量传播时按声明类型转换，例如 const int x = 2.9 应保存为 2
        if (type == DataType::F32) value = FE::AST::VarValue(result.getFloat());
        else if (type == DataType::I32 || type == DataType::I1) value = FE::AST::VarValue(result.getInt());
        else value = result;
        return true;
    }

    void ASTCodeGen::visit(FE::AST::Initializer& node, Module* m)
    {
        (void)m;
        ERROR("Initializer should not appear here, at line %d", node.line_num);
    }
    void ASTCodeGen::visit(FE::AST::InitializerList& node, Module* m)
    {
        (void)m;
        ERROR("InitializerList should not appear here, at line %d", node.line_num);
    }
    void ASTCodeGen::visit(FE::AST::VarDeclarator& node, Module* m)
    {
        (void)m;
        ERROR("VarDeclarator should not appear here, at line %d", node.line_num);
    }
    void ASTCodeGen::visit(FE::AST::ParamDeclarator& node, Module* m)
    {
        (void)m;
        ERROR("ParamDeclarator should not appear here, at line %d", node.line_num);
    }

    void ASTCodeGen::visit(FE::AST::VarDeclaration& node, Module* m)
    {
        if (!curFunc)
        {
            // 顶层变量声明由 Root 统一处理；这里作为兜底
            if (curBlock) handleLocalVarDecl(node, m);
            return;
        }
        handleLocalVarDecl(node, m);
    }

    void ASTCodeGen::handleLocalVarDecl(FE::AST::VarDeclaration& node, Module* m)
    {
        if (!node.decls) return;

        DataType base = convert(node.type);
        if (base == DataType::UNK || base == DataType::VOID) base = DataType::I32;

        for (auto* declarator : *node.decls)
        {
            if (!declarator) continue;

            auto* lval  = dynamic_cast<FE::AST::LeftValExpr*>(declarator->lval);
            auto* entry = lval ? lval->entry : nullptr;
            if (!entry) continue;

            std::vector<int> dims;
            if (lval && lval->indices) dims = evalDims(lval->indices);

            FE::AST::VarAttr attr(node.type, node.isConstDecl, scopeLevel);
            attr.arrayDims = dims;

            size_t      ptrReg = getNewRegId();
            AllocaInst* alloca = dims.empty() ? createAllocaInst(base, ptrReg) : createAllocaInst(base, ptrReg, dims);
            emitAlloca(alloca);

            addLocalVar(entry, attr, ptrReg);

            if (dims.empty())
            {
                initializeLocalScalar(ptrReg, base, declarator->init, m);

                if (node.isConstDecl && declarator->init)
                {
                    FE::AST::VarValue value;
                    if (evalScalarInitializer(declarator->init, base, value))
                        constScopes.back()[entry] = value;
                }
            }
            else
            {
                zeroLocalArray(ptrReg, dims);
                if (declarator->init) initializeLocalArray(ptrReg, attr, declarator->init, base, m);
            }
        }
    }

    void ASTCodeGen::initializeLocalScalar(size_t ptrReg, DataType type, FE::AST::InitDecl* init, Module* m)
    {
        Operand* ptr = getRegOperand(ptrReg);

        if (!init)
        {
            // 未显式初始化的局部标量置零，保证生成的程序行为确定
            Operand* zero = (type == DataType::F32) ? static_cast<Operand*>(getImmeF32Operand(0.0f))
                                                   : static_cast<Operand*>(getImmeI32Operand(0));
            emit(createStoreInst(type, zero, ptr));
            return;
        }

        auto* single = dynamic_cast<FE::AST::Initializer*>(init);
        if (!single)
        {
            // 标量声明中出现花括号初始化列表时，取第一个标量
            auto* list = dynamic_cast<FE::AST::InitializerList*>(init);
            if (list && list->init_list && !list->init_list->empty())
                single = dynamic_cast<FE::AST::Initializer*>(list->init_list->front());
        }
        if (!single || !single->init_val)
        {
            Operand* zero = (type == DataType::F32) ? static_cast<Operand*>(getImmeF32Operand(0.0f))
                                                   : static_cast<Operand*>(getImmeI32Operand(0));
            emit(createStoreInst(type, zero, ptr));
            return;
        }

        size_t   reg  = emitExpr(*single->init_val, m);
        DataType from = lastType == DataType::UNK ? typeOf(*single->init_val) : lastType;
        reg           = convertValue(from, type, reg);

        lastReg  = reg;
        lastType = type;
        emit(createStoreInst(type, reg, ptr));
    }

    void ASTCodeGen::zeroLocalArray(size_t ptrReg, const std::vector<int>& dims)
    {
        size_t total = 1;
        for (int dim : dims) total *= static_cast<size_t>(dim);

        // SysY 的 int/float 均为 4 字节
        int bytes = static_cast<int>(total * sizeof(int));

        CallInst::argList args;
        args.push_back({DataType::PTR, getRegOperand(ptrReg)});
        args.push_back({DataType::I8, getImmeI32Operand(0)});
        args.push_back({DataType::I32, getImmeI32Operand(bytes)});
        args.push_back({DataType::I1, getImmeI32Operand(0)});
        emit(createCallInst(DataType::VOID, "llvm.memset.p0.i32", args));
    }

    void ASTCodeGen::initializeLocalArray(
        size_t ptrReg, const FE::AST::VarAttr& attr, FE::AST::InitDecl* init, DataType type, Module* m)
    {
        const std::vector<int>& dims = attr.arrayDims;
        if (dims.empty() || !init) return;

        size_t total = 1;
        for (int dim : dims) total *= static_cast<size_t>(dim);

        // 局部数组的初值可以是任意运行期表达式，所以不能像全局数组那样做常量折叠；
        // 这里先收集每个标量槽位对应的表达式，再逐项 emit store。
        std::vector<FE::AST::ExprNode*> exprs(total, nullptr);
        flattenLocalInitializer(init, dims, 0, 0, exprs);

        for (size_t flat = 0; flat < exprs.size(); ++flat)
        {
            if (!exprs[flat]) continue;

            size_t   reg  = emitExpr(*exprs[flat], m);
            DataType from = lastType == DataType::UNK ? typeOf(*exprs[flat]) : lastType;
            reg           = convertValue(from, type, reg);

            std::vector<int> indices(dims.size(), 0);
            size_t           remain = flat;
            for (size_t d = dims.size(); d-- > 0;)
            {
                indices[d] = static_cast<int>(remain % static_cast<size_t>(dims[d]));
                remain /= static_cast<size_t>(dims[d]);
            }

            std::vector<Operand*> gepIndices;
            gepIndices.push_back(getImmeI32Operand(0));
            for (int index : indices) gepIndices.push_back(getImmeI32Operand(index));

            size_t gepReg = getNewRegId();
            emit(new GEPInst(type, DataType::I32, getRegOperand(ptrReg), getRegOperand(gepReg), dims, gepIndices));
            emit(createStoreInst(type, reg, getRegOperand(gepReg)));
        }
    }

    void ASTCodeGen::flattenLocalInitializer(FE::AST::InitDecl* init, const std::vector<int>& dims, size_t depth,
        size_t base, std::vector<FE::AST::ExprNode*>& exprs)
    {
        if (!init || depth >= dims.size() || base >= exprs.size()) return;

        std::function<FE::AST::ExprNode*(FE::AST::InitDecl*)> firstExpr;
        firstExpr = [&](FE::AST::InitDecl* decl) -> FE::AST::ExprNode* {
            if (!decl) return nullptr;
            if (auto* single = dynamic_cast<FE::AST::Initializer*>(decl)) return single->init_val;
            if (auto* list = dynamic_cast<FE::AST::InitializerList*>(decl))
            {
                if (!list->init_list) return nullptr;
                for (auto* child : *list->init_list)
                {
                    FE::AST::ExprNode* found = firstExpr(child);
                    if (found) return found;
                }
            }
            return nullptr;
        };

        auto assign = [&](FE::AST::InitDecl* decl, size_t pos) {
            if (pos >= exprs.size()) return;
            FE::AST::ExprNode* expr = firstExpr(decl);
            if (expr) exprs[pos] = expr;
        };

        size_t elementSize = 1;
        for (size_t i = depth + 1; i < dims.size(); ++i) elementSize *= static_cast<size_t>(dims[i]);

        size_t aggregateSize = static_cast<size_t>(dims[depth]) * elementSize;
        size_t end           = base + aggregateSize;
        if (end > exprs.size()) end = exprs.size();

        if (auto* list = dynamic_cast<FE::AST::InitializerList*>(init))
        {
            size_t cursor = base;
            if (!list->init_list) return;

            for (auto* child : *list->init_list)
            {
                if (!child || cursor >= end) break;

                if (elementSize > 1 && dynamic_cast<FE::AST::InitializerList*>(child))
                {
                    size_t element = (cursor - base) / elementSize;
                    if (element >= static_cast<size_t>(dims[depth])) break;

                    size_t childBase = base + element * elementSize;
                    flattenLocalInitializer(child, dims, depth + 1, childBase, exprs);
                    cursor = childBase + elementSize;
                }
                else
                {
                    assign(child, cursor);
                    cursor++;
                }
            }
        }
        else
        {
            assign(init, base);
        }
    }

    void ASTCodeGen::flattenInitializer(FE::AST::InitDecl* init, const std::vector<int>& dims, size_t depth,
        size_t base, std::vector<FE::AST::VarValue>& values, DataType type)
    {
        if (!init || depth >= dims.size() || base >= values.size()) return;

        auto assignScalar = [&](FE::AST::InitDecl* decl, size_t pos) {
            if (!decl || pos >= values.size()) return;

            std::function<bool(FE::AST::InitDecl*, FE::AST::VarValue&)> findFirst =
                [&](FE::AST::InitDecl* node, FE::AST::VarValue& value) -> bool {
                if (!node) return false;
                if (auto* single = dynamic_cast<FE::AST::Initializer*>(node))
                    return single->init_val && evalConst(*single->init_val, value);
                if (auto* list = dynamic_cast<FE::AST::InitializerList*>(node))
                {
                    if (!list->init_list) return false;
                    for (auto* child : *list->init_list)
                    {
                        if (findFirst(child, value)) return true;
                    }
                }
                return false;
            };

            FE::AST::VarValue value;
            if (!findFirst(decl, value)) return;
            if (type == DataType::F32) values[pos] = FE::AST::VarValue(value.getFloat());
            else values[pos] = FE::AST::VarValue(value.getInt());
        };

        size_t elementSize = 1;
        for (size_t i = depth + 1; i < dims.size(); ++i) elementSize *= static_cast<size_t>(dims[i]);

        size_t aggregateSize = static_cast<size_t>(dims[depth]) * elementSize;
        size_t end           = base + aggregateSize;
        if (end > values.size()) end = values.size();

        if (auto* list = dynamic_cast<FE::AST::InitializerList*>(init))
        {
            size_t cursor = base;
            if (!list->init_list) return;

            for (auto* child : *list->init_list)
            {
                if (!child || cursor >= end) break;

                if (elementSize > 1 && dynamic_cast<FE::AST::InitializerList*>(child))
                {
                    size_t element = (cursor - base) / elementSize;
                    if (element >= static_cast<size_t>(dims[depth])) break;

                    size_t childBase = base + element * elementSize;
                    flattenInitializer(child, dims, depth + 1, childBase, values, type);
                    cursor = childBase + elementSize;
                }
                else
                {
                    // 标量（或多余的花括号）按顺序填入当前聚合体的下一个标量槽位
                    assignScalar(child, cursor);
                    cursor++;
                }
            }
        }
        else
        {
            // 聚合体只有一个标量初始化器时，只初始化第一个元素
            assignScalar(init, base);
        }
    }
}  // namespace ME
