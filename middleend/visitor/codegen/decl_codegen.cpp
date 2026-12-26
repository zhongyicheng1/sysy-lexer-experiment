#include <middleend/visitor/codegen/ast_codegen.h>
#include <debug.h>
#include <functional>

namespace ME
{
    // 下面四个节点的语义检查/初始化生成都由 VarDeclaration 统一处理。
    // 如果单独访问到它们，说明 codegen 的调用路径有问题，直接报错。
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

    // 局部变量声明：分配栈空间、清零、按初始化列表生成 store。
    void ASTCodeGen::visit(FE::AST::VarDeclaration& node, Module* m)
    {
        if (!node.decls) return;  // 没有声明项

        // 元素类型：int -> i32，float -> f32；TensorType 会取到元素类型
        auto type = convert(node.type);

        // 一条声明可能包含多个变量：int a, b = 2, c[3];
        for (auto* declarator : *node.decls)
        {
            auto& lhs = static_cast<FE::AST::LeftValExpr&>(*declarator->lval);

            // 从声明左值的 indices 恢复维度：int a[2][3] -> {2,3}
            FE::AST::VarAttr attr(node.type, node.isConstDecl, 0);
            attr.isTensor = node.type && node.type->getTypeGroup() == FE::AST::TypeGroup::TENSOR;
            if (lhs.indices)
                for (auto* dim : *lhs.indices) attr.arrayDims.push_back(dim->attr.val.getInt());

            // 分配栈空间：%reg = alloca [d0 x [d1 x ... x T]]
            auto reg      = getNewRegId();
            auto* address = getRegOperand(reg);
            const auto& dims = attr.arrayDims;

            // alloca 统一插到入口块最前面：保证支配所有使用，也符合 LLVM 惯例
            curFunc->getBlock(0)->insertFront(createAllocaInst(type, reg, dims));

            // 登记：这个寄存器对应哪个变量、什么类型/维度
            reg2attr[reg] = attr;
            name2reg.addSymbol(lhs.entry, reg);

            // 没有初始化器，声明到此结束
            if (!declarator->init) continue;

            // 行主序步长：dims={2,3} -> stride={6,3,1}
            // stride[i] 表示第 i 维走一步跨过多少个元素
            std::vector<size_t> stride(dims.size() + 1, 1);
            for (size_t i = dims.size(); i > 0; --i) stride[i - 1] = stride[i] * dims[i - 1];

            // 把“展平后的第 index 个元素”转成地址：
            // 标量直接返回 alloca 地址；数组用 GEP 把一维下标拆成多维下标
            auto element = [&](size_t index) -> Operand* {
                if (dims.empty()) return address;

                std::vector<Operand*> indices{getImmeI32Operand(0)};  // 先取数组第 0 维
                for (size_t i = 1; i < stride.size(); ++i)
                {
                    indices.push_back(getImmeI32Operand(index / stride[i]));  // 第 i 维下标
                    index %= stride[i];                                       // 余下部分继续拆
                }
                auto result = getNewRegId();
                insert(createGEP_I32Inst(type, address, dims, indices, result));
                return getRegOperand(result);
            };

            // 数组/张量先整体清零，保证初始化列表没写到的位置是 0
            if (!dims.empty())
            {
                CallInst::argList args{{DataType::PTR, address},
                    {DataType::I8, getImmeI32Operand(0)},
                    {DataType::I32, getImmeI32Operand(stride.front() * 4)},  // 元素数 * 4 字节
                    {DataType::I1, getImmeI32Operand(0)}};
                insert(createCallInst(DataType::VOID, "llvm.memset.p0.i32", args));
            }

            // 张量允许用同形状的张量表达式初始化：
            //   tensor int c[4] = a + b * 2;
            // 先算出右侧临时张量，再整体拷贝到 c 的栈空间
            if (attr.isTensor && dynamic_cast<FE::AST::Initializer*>(declarator->init))
            {
                auto* single = static_cast<FE::AST::Initializer*>(declarator->init);
                apply(*this, *single->init_val, m);
                auto it = tensorVals.find(single->init_val);
                ASSERT(it != tensorVals.end() && "tensor initializer has no storage");
                emitTensorCopy(address, false, it->second, false, type, dims);
                continue;
            }

            // 初始化列表的递归生成：
            // depth 表示当前在第几维，start 表示当前填到展平数组的哪个位置
            std::function<void(FE::AST::InitDecl*, size_t, size_t)> emitInit;
            emitInit = [&](FE::AST::InitDecl* init, size_t depth, size_t start) {
                // 标量叶子：算值、转类型、store 到对应元素地址
                if (auto* scalar = dynamic_cast<FE::AST::Initializer*>(init))
                {
                    apply(*this, *scalar->init_val, m);
                    auto value = castReg(convert(scalar->init_val->attr.val.value.type), type, getMaxReg());
                    insert(createStoreInst(type, value, element(start)));
                    return;
                }
                // 列表：逐个 child 处理，cursor 记录下一个标量位置
                auto* list = static_cast<FE::AST::InitializerList*>(init);
                size_t cursor = start;
                if (list->init_list)
                    for (auto* child : *list->init_list)
                    {
                        // 子列表且未到最内层：先对齐到子数组边界，再递归
                        if (dynamic_cast<FE::AST::InitializerList*>(child) && depth < dims.size())
                        {
                            auto width = stride[depth + 1];  // 一个子数组占多少元素
                            // 向上取整到 width 的倍数：{{1,2},{3}} 的 {3} 从下标 3 开始
                            cursor = start + ((cursor - start + width - 1) / width) * width;
                            emitInit(child, depth + 1, cursor);
                            cursor += width;  // 跳过整个子数组
                        }
                        else emitInit(child, depth, cursor++);  // 标量顺序填
                    }
            };
            emitInit(declarator->init, 0, 0);

            // 特例：标量写成空初始化列表 int x = {}; 当 0 处理
            if (dims.empty())
                if (auto* list = dynamic_cast<FE::AST::InitializerList*>(declarator->init);
                    list && (!list->init_list || list->init_list->empty()))
                {
                    Operand* zero = type == DataType::F32 ? static_cast<Operand*>(getImmeF32Operand(0))
                                                           : static_cast<Operand*>(getImmeI32Operand(0));
                    insert(createStoreInst(type, zero, address));
                }
        }
    }
}  // namespace ME
