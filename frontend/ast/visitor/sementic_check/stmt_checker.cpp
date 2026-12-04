#include <frontend/ast/visitor/sementic_check/ast_checker.h>
#include <debug.h>

namespace FE::AST
{
    // 条件表达式：先检查表达式本身，再要求它是“非 void 标量”。
    // if / while / for 的条件都走这里；张量、指针、void 都会被拒绝。
    bool ASTChecker::checkCondition(ExprNode& expr)
    {
        if (!apply(*this, expr)) return false;

        Type* type = expr.attr.val.value.type;
        if (isVoidType(type) || !isScalarType(type))
        {
            reportError(expr, "condition must be a non-void scalar expression");
            return false;
        }
        return true;
    }

    // 只做“类型比较”：actual 能不能作为 expected 的返回值。
    // 不负责遍历表达式、不关心当前函数，那些由 ReturnStmt 做。
    bool ASTChecker::checkReturnType(Type* actual, Type* expected, const Node& node)
    {
        if (!expected)
        {
            reportError(node, "function has no return type");
            return false;
        }
        if (isVoidType(expected))
        {
            reportError(node, "void function cannot return a value");
            return false;
        }
        if (!actual || isVoidType(actual))
        {
            reportError(node, "return value has void type");
            return false;
        }

        if (isTensorType(expected))
        {
            if (!isTensorType(actual))
            {
                reportError(node, "return value is not a tensor");
                return false;
            }
            if (tensorElementType(actual)->getBaseType() != tensorElementType(expected)->getBaseType())
            {
                reportError(node, "tensor element type does not match the function return type");
                return false;
            }
            return true;
        }

        if (isPointerType(expected))
        {
            if (!isPointerType(actual) || pointerElementType(actual) != pointerElementType(expected))
            {
                reportError(node,
                    "return type '" + actual->toString() + "' is not compatible with '" + expected->toString() + "'");
                return false;
            }
            return true;
        }

        if (isPointerType(actual))
        {
            reportError(node,
                "return type '" + actual->toString() + "' is not compatible with '" + expected->toString() + "'");
            return false;
        }

        if (!isNumericType(expected) || !isNumericType(actual))
        {
            reportError(node,
                "return type '" + actual->toString() + "' is not compatible with '" + expected->toString() + "'");
            return false;
        }

        return true;
    }

    bool ASTChecker::visit(ExprStmt& node)
    {
        // 示例实现：表达式语句的语义检查
        // 空表达式直接通过，否则访问内部表达式
        if (!node.expr) return true;
        return apply(*this, *node.expr);
    }

    // 函数定义：确认登记、保存上下文、开作用域、查形参和函数体、检查是否有 return。
    bool ASTChecker::visit(FuncDeclStmt& node)
    {
        if (!node.entry)
        {
            reportError(node, "function has no symbol entry");
            return false;
        }

        if (!symTable.isGlobalScope())
        {
            reportError(node, "function definition is not allowed here");
            return false;
        }

        const std::string& name = node.entry->getName();

        auto registered = funcDecls.find(node.entry);
        if (registered == funcDecls.end() || registered->second != &node)
        {
            reportError(node, "function '" + name + "' was not registered (duplicate declaration?)");
            return false;
        }

        if (!node.retType)
        {
            reportError(node, "function '" + name + "' has no return type");
            return false;
        }

        // 保存外层上下文（正常情况下函数不会嵌套，但保证状态可恢复）
        FuncDeclStmt* savedFunc      = curFunc;
        bool          savedInFunc    = inFunction;
        Type*         savedRetType   = curFuncRetType;
        bool          savedHasReturn = funcHasReturn;
        size_t        savedLoopDepth = loopDepth;

        curFunc        = &node;
        inFunction     = true;
        curFuncRetType = node.retType;
        funcHasReturn  = false;
        loopDepth      = 0;

        symTable.enterScope();

        bool ok = true;
        if (node.params)
        {
            for (auto* param : *node.params)
            {
                if (!param) continue;
                ok = apply(*this, *param) && ok;
            }
        }

        if (node.body)
        {
            // 函数形参与函数体最外层声明属于同一作用域；嵌套块仍由
            // BlockStmt::visit 进入新作用域，从而支持内层遮蔽。
            if (auto* bodyBlock = dynamic_cast<BlockStmt*>(node.body))
            {
                if (bodyBlock->stmts)
                {
                    for (auto* stmt : *bodyBlock->stmts)
                    {
                        if (!stmt) continue;
                        ok = apply(*this, *stmt) && ok;
                    }
                }
            }
            else
            {
                ok = apply(*this, *node.body) && ok;
            }
        }

        if (!isVoidType(node.retType) && !funcHasReturn && name != "main")
        {
            reportError(node, "non-void function '" + name + "' must return a value");
            ok = false;
        }

        symTable.exitScope();

        curFunc        = savedFunc;
        inFunction     = savedInFunc;
        curFuncRetType = savedRetType;
        funcHasReturn  = savedHasReturn;
        loopDepth      = savedLoopDepth;

        return ok;
    }

    bool ASTChecker::visit(VarDeclStmt& node)
    {
        if (!node.decl) return true;
        return apply(*this, *node.decl);
    }

    // 语句块：进入新作用域，逐条检查，退出作用域。
    bool ASTChecker::visit(BlockStmt& node)
    {
        symTable.enterScope();

        bool ok = true;
        if (node.stmts)
        {
            for (auto* stmt : *node.stmts)
            {
                if (!stmt) continue;
                ok = apply(*this, *stmt) && ok;
            }
        }

        symTable.exitScope();
        return ok;
    }

    // return：必须在函数内；有值/无值分别检查；顺便记录张量返回形状。
    bool ASTChecker::visit(ReturnStmt& node)
    {
        if (!inFunction)
        {
            reportError(node, "return statement outside a function");
            return false;
        }

        funcHasReturn = true;

        Type* expected = curFuncRetType ? curFuncRetType : voidType;

        if (node.retExpr)
        {
            bool ok = apply(*this, *node.retExpr);
            if (!ok) return false;

            if (isVoidType(expected))
            {
                reportError(node, "void function cannot return a value");
                return false;
            }

            Type* actual = node.retExpr->attr.val.value.type;
            if (!checkReturnType(actual, expected, node)) ok = false;

            // 记录函数返回张量的形状，供调用点做形状检查与独立缓冲区拷贝
            if (isTensorType(actual) && curFunc)
            {
                const auto& dims = node.retExpr->tensorDims;
                if (!dims.empty())
                {
                    if (curFunc->retDims.empty()) curFunc->retDims = dims;
                    else if (curFunc->retDims != dims)
                    {
                        reportError(node, "inconsistent tensor shapes in return statements");
                        ok = false;
                    }
                }
            }
            return ok;
        }

        if (!isVoidType(expected))
        {
            reportError(node, "non-void function must return a value");
            return false;
        }

        return true;
    }

    // while：检查条件，循环体内 loopDepth+1，使 break/continue 合法。
    bool ASTChecker::visit(WhileStmt& node)
    {
        bool ok = true;

        if (!node.cond)
        {
            reportError(node, "while statement has no condition");
            ok = false;
        }
        else if (!checkCondition(*node.cond))
        {
            ok = false;
        }

        loopDepth++;
        if (node.body) ok = apply(*this, *node.body) && ok;
        loopDepth--;

        return ok;
    }

    // if：条件 + then/else；不改变 loopDepth，分支里的 break 由外层循环决定。
    bool ASTChecker::visit(IfStmt& node)
    {
        bool ok = true;

        if (!node.cond)
        {
            reportError(node, "if statement has no condition");
            ok = false;
        }
        else if (!checkCondition(*node.cond))
        {
            ok = false;
        }

        if (node.thenStmt) ok = apply(*this, *node.thenStmt) && ok;
        if (node.elseStmt) ok = apply(*this, *node.elseStmt) && ok;

        return ok;
    }

    // break：只允许出现在循环里
    bool ASTChecker::visit(BreakStmt& node)
    {
        if (loopDepth == 0)
        {
            reportError(node, "break statement outside a loop");
            return false;
        }
        return true;
    }

    // continue：只允许出现在循环里
    bool ASTChecker::visit(ContinueStmt& node)
    {
        if (loopDepth == 0)
        {
            reportError(node, "continue statement outside a loop");
            return false;
        }
        return true;
    }

    // for：自己开作用域（init 变量不泄漏），检查 init/cond/body/step。
    bool ASTChecker::visit(ForStmt& node)
    {
        symTable.enterScope();

        bool ok = true;

        if (node.init) ok = apply(*this, *node.init) && ok;

        if (node.cond && !checkCondition(*node.cond)) ok = false;

        loopDepth++;
        if (node.body) ok = apply(*this, *node.body) && ok;
        loopDepth--;

        if (node.step) ok = apply(*this, *node.step) && ok;

        symTable.exitScope();
        return ok;
    }
}  // namespace FE::AST
