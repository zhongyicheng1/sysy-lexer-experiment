#include <frontend/ast/visitor/sementic_check/ast_checker.h>
#include <debug.h>

namespace FE::AST
{
    namespace
    {
        VarValue zeroValueOf(Type* type)
        {
            if (type && type->getBaseType() == Type_t::FLOAT) return VarValue(0.0f);
            return VarValue(0);
        }

        size_t productOfDims(const std::vector<int>& dims, size_t start)
        {
            size_t result = 1;
            for (size_t i = start; i < dims.size(); ++i) result *= static_cast<size_t>(dims[i]);
            return result;
        }
    }  // namespace

    bool ASTChecker::visit(Initializer& node)
    {
        // 示例实现：单个初始化器的语义检查
        // 1) 访问初始化值表达式
        // 2) 将子表达式的属性拷贝到当前节点
        ASSERT(node.init_val && "Null initializer value");
        bool res  = apply(*this, *node.init_val);
        node.attr = node.init_val->attr;
        return res;
    }

    bool ASTChecker::visit(InitializerList& node)
    {
        // 示例实现：初始化器列表的语义检查
        // 遍历列表中的每个初始化器并逐个访问
        if (!node.init_list) return true;
        bool res = true;
        for (auto* init : *(node.init_list))
        {
            if (!init) continue;
            res = apply(*this, *init) && res;
        }
        return res;
    }

    bool ASTChecker::visit(VarDeclarator& node)
    {
        // 该节点本身不携带声明类型/作用域信息，真正的变量注册由 VarDeclaration 完成。
        // 这里只保证节点可被单独访问时，左值标记与初始化表达式得到检查。
        if (!node.lval)
        {
            reportError(node, "variable declarator has no lvalue");
            return false;
        }

        auto* lval = dynamic_cast<LeftValExpr*>(node.lval);
        if (!lval)
        {
            reportError(*node.lval, "variable declarator must contain a left-value expression");
            return false;
        }

        lval->isLval = true;
        lval->attr.val.isConstexpr = false;

        if (!node.init) return true;

        bool res = apply(*this, *node.init);
        node.attr = node.init->attr;
        return res;
    }

    // 形参：校验类型/维度，算出它在符号表里的类型，并登记进函数作用域。
    // 数组形参退化为“元素指针”，只保留后续维；张量形参保留 TensorType + 尾维。
    bool ASTChecker::visit(ParamDeclarator& node)
    {
        if (!node.entry)
        {
            reportError(node, "parameter has no symbol entry");
            return false;
        }
        if (!node.type || isVoidType(node.type))
        {
            reportError(node, "parameter '" + node.entry->getName() + "' cannot have void type");
            return false;
        }

        bool     ok   = true;
        bool     isTensor = isTensorType(node.type);
        VarAttr  attr(node.type, false, 0);
        Type*    exprType = node.type;

        attr.isTensor = isTensor;

        if (isTensor && (!node.dims || node.dims->empty()))
        {
            reportError(node, "tensor parameter '" + node.entry->getName() + "' must declare its shape");
            ok = false;
        }

        if (node.dims && !node.dims->empty())
        {
            std::vector<int> tailDims;

            for (size_t i = 0; i < node.dims->size(); ++i)
            {
                ExprNode* dim = (*node.dims)[i];
                if (!dim)
                {
                    reportError(node, "parameter '" + node.entry->getName() + "' has an empty array dimension");
                    ok = false;
                    continue;
                }

                if (!apply(*this, *dim))
                {
                    ok = false;
                    continue;
                }

                if (!dim->attr.val.isConstexpr || !isIntegerType(dim->attr.val.value.type))
                {
                    reportError(*dim, "array parameter dimension must be a constant integer expression");
                    ok = false;
                    continue;
                }

                int value = dim->attr.val.getInt();
                if (i == 0)
                {
                    // 第一维在形参中会退化为指针；-1 表示 int a[]，正数表示 int a[N]。
                    if (value == 0 || value < -1)
                    {
                        reportError(*dim, "invalid array parameter dimension");
                        ok = false;
                    }
                    if (isTensor && value != -1)
                    {
                        reportError(*dim, "the first dimension of a tensor parameter must be empty ('[]')");
                        ok = false;
                    }
                    continue;
                }

                if (value <= 0)
                {
                    reportError(*dim, "array parameter dimension must be positive");
                    ok = false;
                    continue;
                }
                tailDims.push_back(value);
            }

            if (isTensor)
            {
                // 张量形参：首维未知，其余维度保留在 arrayDims 中
                attr.arrayDims     = tailDims;
                attr.type          = node.type;
                attr.isTensorParam = true;
                exprType           = node.type;
            }
            else
            {
                // 数组形参退化为指向元素的指针
                attr.type      = TypeFactory::getPtrType(node.type);
                attr.arrayDims = tailDims;
                exprType       = attr.type;
            }
        }

        node.attr.val.value.type = exprType;
        node.attr.val.isConstexpr = false;

        if (!addVariable(node.entry, attr, node)) ok = false;
        return ok;
    }

    // 变量声明主干：解析维度 -> 登记符号 -> 检查初值 -> 把展平初值写回符号表。
    // 一条声明可能包含多个声明项（int a, b = 2, c[3]），共用同一个类型。
    bool ASTChecker::visit(VarDeclaration& node)
    {
        if (!node.type)
        {
            reportError(node, "variable declaration has no type");
            return false;
        }
        if (isVoidType(node.type))
        {
            reportError(node, "variable type cannot be void");
            return false;
        }
        if (!node.decls) return true;

        bool isGlobal = symTable.isGlobalScope();
        bool ok       = true;

        for (auto* declarator : *node.decls)
        {
            if (!declarator) continue;

            auto* lval = dynamic_cast<LeftValExpr*>(declarator->lval);
            if (!lval || !lval->entry)
            {
                reportError(*declarator, "variable declarator has no valid left-value");
                ok = false;
                continue;
            }

            const std::string& name = lval->entry->getName();

            VarAttr attr(node.type, node.isConstDecl, 0);
            bool    dimsOk = true;
            bool    isTensor = isTensorType(node.type);
            attr.isTensor    = isTensor;

            // lval->indices 在声明中表示数组维度，而不是运行期下标
            if (lval->indices)
            {
                for (auto* dim : *lval->indices)
                {
                    if (!dim)
                    {
                        reportError(*declarator, "array dimension of '" + name + "' is empty");
                        dimsOk = false;
                        continue;
                    }

                    if (!apply(*this, *dim))
                    {
                        dimsOk = false;
                        continue;
                    }

                    if (!dim->attr.val.isConstexpr || !isIntegerType(dim->attr.val.value.type))
                    {
                        reportError(*dim, "array dimension of '" + name + "' must be a constant integer expression");
                        dimsOk = false;
                        continue;
                    }

                    int value = dim->attr.val.getInt();
                    if (value <= 0)
                    {
                        reportError(*dim, "array dimension of '" + name + "' must be positive");
                        dimsOk = false;
                        continue;
                    }
                    attr.arrayDims.push_back(value);
                }
            }

            if (isTensor && attr.arrayDims.empty())
            {
                reportError(*declarator, "tensor variable '" + name + "' must declare its shape");
                dimsOk = false;
            }

            // 声明左值本身也应被标记，供后续阶段使用
            lval->isLval                = true;
            lval->attr.val.isConstexpr  = false;
            lval->attr.val.value.type   = (attr.arrayDims.empty() || isTensor) ? node.type
                                                                               : TypeFactory::getPtrType(node.type);

            if (!dimsOk) ok = false;

            if (!addVariable(lval->entry, attr, *declarator))
            {
                ok = false;
                continue;
            }

            if (node.isConstDecl && !declarator->init)
            {
                reportError(*declarator, "const variable '" + name + "' must be initialized");
                ok = false;
            }

            bool requireConst = isGlobal || node.isConstDecl;
            bool fillInitList = isGlobal || node.isConstDecl;

            size_t total = 1;
            for (int dim : attr.arrayDims) total *= static_cast<size_t>(dim);

            Type* elemType = isTensor ? tensorElementType(node.type) : node.type;

            std::vector<VarValue> initList(total, zeroValueOf(elemType));
            bool                  initValid = true;

            if (declarator->init)
            {
                if (attr.arrayDims.empty())
                {
                    checkScalarInitializer(
                        declarator->init, elemType, 0, requireConst, isGlobal, initList, initValid);
                }
                else
                {
                    if (dynamic_cast<InitializerList*>(declarator->init))
                    {
                        checkInitializer(declarator->init, elemType, attr.arrayDims, 0, 0, requireConst, isGlobal,
                            initList, initValid);
                    }
                    else if (isTensor)
                    {
                        // 张量允许用同形状的张量表达式初始化，例如
                        // tensor int c[4] = a + b * 2;
                        auto* single = dynamic_cast<Initializer*>(declarator->init);
                        if (!single || !single->init_val)
                        {
                            reportError(*declarator->init, "invalid tensor initializer");
                            initValid = false;
                        }
                        else if (isGlobal)
                        {
                            reportError(*declarator->init,
                                "global tensor must be initialized with a constant initializer list");
                            initValid = false;
                        }
                        else if (!apply(*this, *single->init_val))
                        {
                            initValid = false;
                        }
                        else
                        {
                            Type* initType = single->init_val->attr.val.value.type;
                            if (!isTensorType(initType) ||
                                tensorElementType(initType)->getBaseType() != elemType->getBaseType())
                            {
                                reportError(*single->init_val, "tensor initializer type does not match");
                                initValid = false;
                            }
                            else if (!sameTensorShape(attr.arrayDims, single->init_val->tensorDims))
                            {
                                reportError(*single->init_val, "tensor initializer shape does not match");
                                initValid = false;
                            }
                        }
                    }
                    else
                    {
                        reportError(*declarator->init, "array '" + name + "' must be initialized with a brace list");
                        initValid = false;
                    }
                }
            }

            if (!initValid) ok = false;

            // VarAttr 在 addVariable 时已被复制进符号表，这里把初值信息补写回去
            VarAttr* stored = symTable.getSymbol(lval->entry);
            if (stored)
            {
                if (fillInitList) stored->initList = initList;
                if (isGlobal) glbSymbols[lval->entry] = *stored;
            }
        }

        return ok;
    }

    // 往展平数组的 index 位置填一个“标量”初值。
    // 负责：位置越界、多余花括号、类型必须是标量、全局/const 的常量性、按元素类型存值。
    bool ASTChecker::checkScalarInitializer(FE::AST::InitDecl* init, Type* baseType, size_t index,
        bool requireConst, bool isGlobal, std::vector<VarValue>& initList, bool& ok)
    {
        if (!init) return ok;

        // 展平数组已经填满，还有初始化器 -> 过量
        if (index >= initList.size())
        {
            reportError(*init, "too many initializers");
            ok = false;
            return false;
        }

        // 标量位置遇到 {}：取第一个叶子，多余花括号忽略
        if (auto* list = dynamic_cast<InitializerList*>(init))
        {
            if (!list->init_list || list->init_list->empty()) return ok;

            // 标量/单个元素外多余的花括号：取第一个标量叶子
            for (auto* child : *list->init_list)
            {
                if (!child) continue;
                return checkScalarInitializer(child, baseType, index, requireConst, isGlobal, initList, ok);
            }
            return ok;
        }

        auto* single = dynamic_cast<Initializer*>(init);
        if (!single)
        {
            reportError(*init, "invalid initializer");
            ok = false;
            return false;
        }
        if (!single->init_val) return ok;

        // 先检查初始化表达式本身（可能含未定义变量、除零等）
        if (!apply(*this, *single->init_val))
        {
            ok = false;
            return false;
        }

        // 初始化值必须是标量
        Type* actualType = single->init_val->attr.val.value.type;
        if (isVoidType(actualType) || !isScalarType(actualType))
        {
            reportError(*single->init_val, "initializer must be a scalar value");
            ok = false;
            return false;
        }
        // 目标元素类型必须是数值
        if (!isNumericType(baseType))
        {
            reportError(*single->init_val, "cannot initialize a non-numeric variable with this expression");
            ok = false;
            return false;
        }

        // 全局/const 要求编译期常量
        if (requireConst && !single->init_val->attr.val.isConstexpr)
        {
            reportError(*single->init_val,
                isGlobal ? "global initializer must be a constant expression"
                         : "const initializer must be a constant expression");
            ok = false;
        }

        // 按目标元素类型存：float -> getFloat，int -> getInt
        const VarValue& value = single->init_val->attr.val.value;
        if (baseType->getBaseType() == Type_t::FLOAT)
            initList[index] = VarValue(value.getFloat());
        else
            initList[index] = VarValue(value.getInt());

        return ok;
    }

    // 初始化列表的核心递归：
    // dims 是数组形状，depth 是当前处在第几维，baseIndex 是当前聚合体在展平数组里的起点。
    // 思路：把“嵌套的花括号”映射成“展平数组的区间”，标量叶子按 cursor 顺序填。
    bool ASTChecker::checkInitializer(InitDecl* init, Type* baseType, const std::vector<int>& dims, size_t depth,
        size_t baseIndex, bool requireConst, bool isGlobal, std::vector<VarValue>& initList, bool& ok)
    {
        if (!init) return ok;
        if (!baseType)
        {
            reportError(*init, "initializer has no element type");
            ok = false;
            return false;
        }

        // 已经到最内层：交给标量初始化处理
        if (dims.empty() || depth >= dims.size())
            return checkScalarInitializer(init, baseType, baseIndex, requireConst, isGlobal, initList, ok);

        // elementSize：当前层一个“子数组”占多少个标量
        // end：当前聚合体的结束位置（用于判过量）
        size_t elementSize = productOfDims(dims, depth + 1);
        size_t end         = baseIndex + static_cast<size_t>(dims[depth]) * elementSize;
        if (end > initList.size())
        {
            reportError(*init, "initializer exceeds array size");
            ok = false;
            end = initList.size();
        }

        // 当前是列表：逐个 child 填
        if (auto* list = dynamic_cast<InitializerList*>(init))
        {
            if (!list->init_list) return ok;

            size_t cursor = baseIndex;  // 下一个可填的标量位置
            for (auto* child : *list->init_list)
            {
                if (!child) continue;
                if (cursor >= end)  // 当前聚合体已填满
                {
                    reportError(*list, "too many initializers");
                    ok = false;
                    break;
                }

                // 子列表：先对齐到子数组边界，再递归进下一维
                if (elementSize > 1 && dynamic_cast<InitializerList*>(child))
                {
                    size_t element = (cursor - baseIndex) / elementSize;  // 第几个子数组
                    if (element >= static_cast<size_t>(dims[depth]))
                    {
                        reportError(*child, "too many initializers");
                        ok = false;
                        break;
                    }

                    size_t childBase = baseIndex + element * elementSize;
                    checkInitializer(
                        child, baseType, dims, depth + 1, childBase, requireConst, isGlobal, initList, ok);
                    cursor = childBase + elementSize;  // 跳过整个子数组
                }
                else
                {
                    // 标量叶子（或多余花括号）按顺序填入当前聚合体的下一个标量槽位
                    checkScalarInitializer(child, baseType, cursor, requireConst, isGlobal, initList, ok);
                    cursor++;
                }
            }
            return ok;
        }

        // 当前是单个值而不是列表
        if (auto* single = dynamic_cast<Initializer*>(init))
        {
            // 最外层必须是花括号：int a[2] = 1, 2; 非法
            if (depth == 0)
            {
                reportError(*single, "array initializer must be brace-enclosed");
                ok = false;
                return false;
            }

            // 深层聚合体使用单个标量时，只初始化第一个元素
            return checkScalarInitializer(init, baseType, baseIndex, requireConst, isGlobal, initList, ok);
        }

        reportError(*init, "invalid initializer");
        ok = false;
        return false;
    }
}  // namespace FE::AST
