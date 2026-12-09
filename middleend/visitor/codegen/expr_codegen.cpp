#include <middleend/visitor/codegen/ast_codegen.h>
#include <functional>

namespace ME
{
    namespace
    {
        // 取张量的元素类型；非张量原样返回
        FE::AST::Type* tensorElem(FE::AST::Type* t)
        {
            if (t && t->getTypeGroup() == FE::AST::TypeGroup::TENSOR)
                return static_cast<FE::AST::TensorType*>(t)->elem;
            return t;
        }
    }  // namespace

    // 左值：算出地址（lval2ptr），需要值时再 load。
    void ASTCodeGen::visit(FE::AST::LeftValExpr& node, Module* m)
    {
        // 先查局部符号表；查不到（-1）说明是全局变量
        size_t reg    = name2reg.getReg(node.entry);
        bool   global = reg == static_cast<size_t>(-1);

        // 变量属性：类型、维度（全局从 glbSymbols 取）
        const auto& attr = global ? glbSymbols.at(node.entry) : reg2attr.at(reg);

        // 基地址：全局符号 @g，或 alloca/形参寄存器
        Operand* ptr = global ? static_cast<Operand*>(getGlobalOperand(node.entry->getName()))
                              : static_cast<Operand*>(getRegOperand(reg));

        // 指针形参（数组/张量）本身已指向元素，不需要 GEP 的前导 0
        bool parameter = !global && paramPtrTab.count(reg);

        // 元素类型：int -> i32，float -> f32
        auto type = convert(attr.type);

        std::vector<Operand*> indices;

        // 本地数组：alloca 得到的是“指向整个数组”的指针，先补 0 选择第 0 个元素
        if (!parameter && !attr.arrayDims.empty()) indices.push_back(getImmeI32Operand(0));

        // 逐个下标：先算下标表达式，再统一转成 i32
        if (node.indices)
            for (auto* index : *node.indices)
            {
                apply(*this, *index, m);
                auto indexReg = castReg(convert(index->attr.val.value.type), DataType::I32, getMaxReg());
                indices.push_back(getRegOperand(indexReg));
            }

        // 结果类型：PTR 表示“部分下标/无下标”，否则是标量元素
        auto resultType = convert(node.attr.val.value.type);

        // 结果应该是指针时再补一个 0：让 a[i] 指向 a[i][0]
        if (resultType == DataType::PTR && (!parameter || !indices.empty()))
            indices.push_back(getImmeI32Operand(0));

        // 生成 GEP：type 由 attr.arrayDims 拼成 [d0 x [d1 x ... x T]]
        if (!indices.empty())
        {
            auto address = getNewRegId();
            insert(createGEP_I32Inst(type, ptr, attr.arrayDims, indices, address));
            ptr = getRegOperand(address);
        }

        // 记下左值地址，赋值时 store 用
        lval2ptr[&node] = ptr;

        // 整体张量：不 load，把元素首地址交给张量运算/拷贝
        bool tensorValue =
            node.attr.val.value.type && node.attr.val.value.type->getTypeGroup() == FE::AST::TypeGroup::TENSOR;
        if (tensorValue)
        {
            tensorVals[&node] = ptr;
            return;
        }

        // 标量元素：load 出值
        if (resultType != DataType::PTR) insert(createLoadInst(type, ptr, getNewRegId()));

        // 指针值但没有生成 GEP（指针形参、无下标）：生成指向首元素的 GEP
        else if (indices.empty())
            insert(createGEP_I32Inst(type, ptr, attr.arrayDims, {getImmeI32Operand(0)}, getNewRegId()));
    }

    void ASTCodeGen::visit(FE::AST::LiteralExpr& node, Module* m)//把 AST 里的一个常量，变成 IR 里的一个寄存器。
    {//自变量：源码里直接写出来的常量
        (void)m;
        // ① 字面量的类型已经在语义阶段确定，存在 node.attr.val.value.type
        // ② 生成一个寄存器，里面存字面量的值
        // 字面量：用一个 add/fadd 立即数指令“制造”一个寄存器
        size_t reg = getNewRegId();
        switch (node.literal.type->getBaseType())
        {
            case FE::AST::Type_t::INT:
            case FE::AST::Type_t::LL:  // treat as I32
            {
                // ② 整数：%reg = add val, 0
                int             val  = node.literal.getInt();
                ArithmeticInst* inst = createArithmeticI32Inst_ImmeAll(Operator::ADD, val, 0, reg);  // reg = val + 0
                insert(inst);
                break;
            }
            // ③ 浮点：%reg = fadd val, 0.0

            case FE::AST::Type_t::FLOAT:
            {
                float           val  = node.literal.getFloat();
                ArithmeticInst* inst = createArithmeticF32Inst_ImmeAll(Operator::FADD, val, 0, reg);  // reg = val + 0
                insert(inst);
                break;
            }
            default: ERROR("Unsupported literal type");
        }
    }

    // 一元表达式：张量走逐元素，标量走框架的 handleUnaryCalc
    void ASTCodeGen::visit(FE::AST::UnaryExpr& node, Module* m)
    {
        if (isTensorNode(*node.expr))
        {
            handleTensorUnary(node, *node.expr, m);
            return;
        }
        handleUnaryCalc(*node.expr, node.op, curBlock, m);
    }

    // 标量赋值：算地址、算右值、类型转换、store，再 load 作为表达式结果
    void ASTCodeGen::handleAssign(FE::AST::LeftValExpr& lhs, FE::AST::ExprNode& rhs, Module* m)
    {
        apply(*this, lhs, m);                       // 左值：生成地址
        auto* address = lval2ptr.at(&lhs);

        apply(*this, rhs, m);                       // 右值：生成值
        auto type  = convert(lhs.attr.val.value.type);
        auto value = castReg(convert(rhs.attr.val.value.type), type, getMaxReg());
        insert(createStoreInst(type, value, address));

        // 赋值表达式本身有值：再 load 回来
        insert(createLoadInst(type, address, getNewRegId()));
    }

    // 短路求值：用一个临时 i1 槽保存结果，用分支决定是否求右侧
    size_t ASTCodeGen::logical(FE::AST::ExprNode& lhs, FE::AST::ExprNode& rhs, bool isAnd, Module* m)
    {
        // 结果槽放在入口块
        auto slot = getNewRegId();
        curFunc->getBlock(0)->insertFront(createAllocaInst(DataType::I1, slot));

        // 先算左侧并转 i1，存进结果槽
        apply(*this, lhs, m);
        auto test = castReg(convert(lhs.attr.val.value.type), DataType::I1, getMaxReg());
        insert(createStoreInst(DataType::I1, test, getRegOperand(slot)));

        auto* next = createBlock();  // 需要继续算右侧
        auto* end  = createBlock();  // 直接短路到结束

        // &&：左侧真才继续；||：左侧假才继续
        insert(createBranchInst(test, isAnd ? next->blockId : end->blockId,
            isAnd ? end->blockId : next->blockId));

        // 右侧块：算右侧，覆盖结果槽，再跳结束
        enterBlock(next);
        apply(*this, rhs, m);
        auto value = castReg(convert(rhs.attr.val.value.type), DataType::I1, getMaxReg());
        insert(createStoreInst(DataType::I1, value, getRegOperand(slot)));
        insert(createBranchInst(end->blockId));

        // 汇合块：load 结果
        enterBlock(end);
        auto result = getNewRegId();
        insert(createLoadInst(DataType::I1, getRegOperand(slot), result));
        return result;
    }

    void ASTCodeGen::handleLogicalAnd(
        FE::AST::BinaryExpr&, FE::AST::ExprNode& lhs, FE::AST::ExprNode& rhs, Module* m)
    {
        logical(lhs, rhs, true, m);
    }

    void ASTCodeGen::handleLogicalOr(
        FE::AST::BinaryExpr&, FE::AST::ExprNode& lhs, FE::AST::ExprNode& rhs, Module* m)
    {
        logical(lhs, rhs, false, m);
    }

    // 二元表达式：按“赋值 / 张量 / 短路 / 普通算术”分派
    void ASTCodeGen::visit(FE::AST::BinaryExpr& node, Module* m)
    {
        using Op = FE::AST::Operator;
        bool lhsTensor = isTensorNode(*node.lhs);
        bool rhsTensor = isTensorNode(*node.rhs);

        // 赋值：左侧是整体张量走张量拷贝，否则走标量 store
        if (node.op == Op::ASSIGN)
        {
            auto* lhs = dynamic_cast<FE::AST::LeftValExpr*>(node.lhs);
            if (lhs && isTensorNode(*lhs))
            {
                handleTensorAssign(*lhs, *node.rhs, m);
                tensorVals[&node] = lval2ptr.at(lhs);
            }
            else handleAssign(*lhs, *node.rhs, m);
            return;
        }

        // 任一侧是张量：矩阵乘走 @，其余走逐元素
        if (lhsTensor || rhsTensor)
        {
            if (node.op == Op::MATMUL) handleTensorMatmul(node, *node.lhs, *node.rhs, m);
            else handleTensorBinary(node, *node.lhs, *node.rhs, m);
            return;
        }

        // 普通标量：短路与/或单独处理，其余交给框架的 handleBinaryCalc
        switch (node.op)
        {
            case Op::AND: handleLogicalAnd(node, *node.lhs, *node.rhs, m); break;
            case Op::OR: handleLogicalOr(node, *node.lhs, *node.rhs, m); break;
            default: handleBinaryCalc(*node.lhs, *node.rhs, node.op, curBlock, m); break;
        }
    }

    // 函数调用：准备实参、发 call、处理返回值
    void ASTCodeGen::visit(FE::AST::CallExpr& node, Module* m)
    {
        auto* decl = funcDecls.at(node.func);  // 从签名表取函数
        CallInst::argList args;

        if (node.args)
            for (size_t i = 0; i < node.args->size(); ++i)
            {
                auto* arg   = (*node.args)[i];
                auto* param = (*decl->params)[i];

                // 张量形参：直接把张量首地址当 ptr 传
                bool tensorParam = param->type && param->type->getTypeGroup() == FE::AST::TypeGroup::TENSOR;
                if (tensorParam)
                {
                    apply(*this, *arg, m);
                    auto it = tensorVals.find(arg);
                    ASSERT(it != tensorVals.end() && "tensor argument has no storage");
                    args.emplace_back(DataType::PTR, it->second);
                    continue;
                }

                // 数组形参（dims 非空）也退化为 ptr；标量按值传
                auto type = param->dims && !param->dims->empty() ? DataType::PTR : convert(param->type);
                apply(*this, *arg, m);
                args.emplace_back(type, getRegOperand(castReg(convert(arg->attr.val.value.type), type, getMaxReg())));
            }

        // 返回值类型：张量在 IR 层是 ptr
        bool tensorRet = decl->retType && decl->retType->getTypeGroup() == FE::AST::TypeGroup::TENSOR;
        auto type      = tensorRet ? DataType::PTR : convert(decl->retType);

        if (type == DataType::VOID) insert(createCallInst(type, node.func->getName(), args));
        else
        {
            insert(createCallInst(type, node.func->getName(), args, getNewRegId()));
            if (tensorRet)
            {
                Operand* raw = getRegOperand(getMaxReg());
                if (!node.tensorDims.empty())
                {
                    // 立即把返回值拷贝到调用方的独立临时缓冲区：
                    // 1) 避免被后续调用覆盖栈帧；2) 让两个返回张量的表达式互不影响
                    auto     elem = convert(tensorElem(decl->retType));
                    Operand* tmp  = newTensorTemp(node.tensorDims, elem);
                    emitTensorCopy(tmp, false, raw, false, elem, node.tensorDims);
                    tensorVals[&node] = tmp;
                }
                else tensorVals[&node] = raw;
            }
        }
    }

    // 逗号表达式：顺序求值，结果取最后一个
    void ASTCodeGen::visit(FE::AST::CommaExpr& node, Module* m)
    {
        for (auto* expr : *node.exprs) apply(*this, *expr, m);
    }

    // ===================== 张量代码生成 =====================

    // 形状 -> 元素总数
    static size_t tensorSize(const std::vector<int>& shape)
    {
        size_t n = 1;
        for (int d : shape) n *= static_cast<size_t>(d);
        return n;
    }

    // 判断一个表达式节点的值是不是张量
    bool ASTCodeGen::isTensorNode(FE::AST::ExprNode& node)
    {
        return node.attr.val.value.type &&
               node.attr.val.value.type->getTypeGroup() == FE::AST::TypeGroup::TENSOR;
    }

    // 在入口块分配一个形状为 shape 的临时张量，返回元素首地址
    Operand* ASTCodeGen::newTensorTemp(const std::vector<int>& shape, DataType elem)
    {
        size_t reg = getNewRegId();
        curFunc->getBlock(0)->insertFront(createAllocaInst(elem, reg, shape));
        return getRegOperand(reg);
    }

    // 取张量第 idx 个元素的地址：统一用 [0, idx] 平铺寻址
    // （第一维 0 保证无论基地址是“数组指针”还是“元素指针”，都从首元素开始算）
    Operand* ASTCodeGen::tensorElemPtr(
        Operand* base, DataType elem, size_t total, size_t idxReg, bool parameter)
    {
        (void)parameter;
        size_t res = getNewRegId();
        insert(createGEP_I32Inst(
            elem, base, {static_cast<int>(total)}, {getImmeI32Operand(0), getRegOperand(idxReg)}, res));
        return getRegOperand(res);
    }

    // 生成一个运行时的计数循环：for (i = 0; i < count; i++) body(i)
    // body 内部往当前块追加指令；嵌套调用即可生成多层循环
    void ASTCodeGen::emitCountedLoop(size_t count, const std::function<void(size_t)>& body)
    {
        // 计数器放在入口块，初始化为 0
        size_t slot = getNewRegId();
        curFunc->getBlock(0)->insertFront(createAllocaInst(DataType::I32, slot));
        insert(createStoreInst(DataType::I32, getImmeI32Operand(0), getRegOperand(slot)));

        auto* cond  = createBlock();
        auto* bodyB = createBlock();
        auto* end   = createBlock();
        insert(createBranchInst(cond->blockId));

        // cond：load i，比较 i < count，真跳 body 假跳 end
        enterBlock(cond);
        size_t iReg = getNewRegId();
        insert(createLoadInst(DataType::I32, getRegOperand(slot), iReg));
        size_t cmp = getNewRegId();
        insert(createIcmpInst_ImmeRight(ICmpOp::SLT, iReg, static_cast<int>(count), cmp));
        insert(createBranchInst(cmp, bodyB->blockId, end->blockId));

        // body：执行回调；若没终结，则 i++ 并跳回 cond
        enterBlock(bodyB);
        body(iReg);
        if (!terminated())
        {
            size_t v = getNewRegId();
            insert(createLoadInst(DataType::I32, getRegOperand(slot), v));
            size_t nv = getNewRegId();
            insert(createArithmeticI32Inst_ImmeLeft(Operator::ADD, 1, v, nv));
            insert(createStoreInst(DataType::I32, nv, getRegOperand(slot)));
            insert(createBranchInst(cond->blockId));
        }
        enterBlock(end);
    }

    // 张量整体拷贝：total 次 load + store
    void ASTCodeGen::emitTensorCopy(Operand* dst, bool dstParam, Operand* src, bool srcParam, DataType elem,
        const std::vector<int>& shape)
    {
        size_t total = tensorSize(shape);
        emitCountedLoop(total, [&](size_t i) {
            // ③ 算源地址 &src[i]
            Operand* s = tensorElemPtr(src, elem, total, i, srcParam);
            // ④ 算目标地址 &dst[i]
            Operand* d = tensorElemPtr(dst, elem, total, i, dstParam);
             // ⑤ 取一个中间寄存器，load 再 store
            size_t   v = getNewRegId();
            insert(createLoadInst(elem, s, v));
            insert(createStoreInst(elem, v, d));
        });
    }

    // 张量整体赋值：算左值地址、算右值首地址、整体拷贝
    void ASTCodeGen::handleTensorAssign(FE::AST::LeftValExpr& lhs, FE::AST::ExprNode& rhs, Module* m)
    {

        apply(*this, lhs, m);
        Operand* dst = lval2ptr.at(&lhs);

        apply(*this, rhs, m);
        auto* src = tensorVals.at(&rhs);
//转换类型拷贝
        auto elem = convert(tensorElem(lhs.attr.val.value.type));
        emitTensorCopy(dst, false, src, false, elem, lhs.tensorDims);
    }

    // 张量一元运算：+t 直接拷贝，-t 逐元素取负
    void ASTCodeGen::handleTensorUnary(FE::AST::UnaryExpr& node, FE::AST::ExprNode& operand, Module* m)
    {
        // ① 先算操作数，拿到它的首地址
        apply(*this, operand, m);
        Operand* src   = tensorVals.at(&operand);
        // ② 元素类型、形状、元素总数
        auto     elem  = convert(tensorElem(node.attr.val.value.type));
        auto     shape = node.tensorDims;
        size_t   total = tensorSize(shape);
        // ③ 结果临时张量
        Operand* dst   = newTensorTemp(shape, elem);
        // ④ 逐元素循环
        emitCountedLoop(total, [&](size_t i) {
            Operand* s = tensorElemPtr(src, elem, total, i, false);
            size_t   v = getNewRegId();
            insert(createLoadInst(elem, s, v));

            // +t：结果就是原值；-t：0 - v
            size_t r = v;
            if (node.op == FE::AST::Operator::SUB)
            {
                r = getNewRegId();
                if (elem == DataType::F32)
                    insert(createArithmeticF32Inst_ImmeLeft(Operator::FSUB, 0.0f, v, r));
                else
                    insert(createArithmeticI32Inst_ImmeLeft(Operator::SUB, 0, v, r));
            }
            insert(createStoreInst(elem, r, tensorElemPtr(dst, elem, total, i, false)));
        });

        tensorVals[&node] = dst;
    }

    // 张量逐元素二元运算：支持 张量⊗张量、张量⊗标量（标量广播）
    void ASTCodeGen::handleTensorBinary(
        FE::AST::BinaryExpr& node, FE::AST::ExprNode& lhs, FE::AST::ExprNode& rhs, Module* m)
    {
        bool lhsTensor = isTensorNode(lhs);
        bool rhsTensor = isTensorNode(rhs);

        // 先分别求值：张量留首地址，标量留寄存器
        // 标量在循环外只算一次，循环内复用，实现“广播”
            // 把左边翻译成 IR：
    //   张量 -> 首地址存进 tensorVals[&lhs]
    //   标量 -> 值留在 getMaxReg()
        apply(*this, lhs, m);
        Operand* lhsPtr = lhsTensor ? tensorVals.at(&lhs) : nullptr;
        size_t   lhsReg = lhsTensor ? 0 : getMaxReg();

        apply(*this, rhs, m);
        Operand* rhsPtr = rhsTensor ? tensorVals.at(&rhs) : nullptr;
        size_t   rhsReg = rhsTensor ? 0 : getMaxReg();

        auto     elem  = convert(tensorElem(node.attr.val.value.type));
        auto     shape = node.tensorDims;
        size_t   total = tensorSize(shape);
        Operand* dst   = newTensorTemp(shape, elem);

        // AST 运算符 -> IR 运算符（float 用 FADD/FMUL 等）
        bool isFloat = elem == DataType::F32;
        FE::AST::Operator astOp = node.op;
        Operator op = Operator::OTHER;
        if (astOp == FE::AST::Operator::ADD) op = isFloat ? Operator::FADD : Operator::ADD;
        else if (astOp == FE::AST::Operator::SUB) op = isFloat ? Operator::FSUB : Operator::SUB;
        else if (astOp == FE::AST::Operator::MUL) op = isFloat ? Operator::FMUL : Operator::MUL;
        else if (astOp == FE::AST::Operator::DIV) op = isFloat ? Operator::FDIV : Operator::DIV;
        else if (astOp == FE::AST::Operator::MOD) op = Operator::MOD;

        // 逐元素：取两侧操作数（张量 load，标量用预先算好的寄存器），运算，存结果
        emitCountedLoop(total, [&](size_t i) {
            size_t   lv = lhsReg;
            size_t   rv = rhsReg;
            Operand* lp = nullptr;
            Operand* rp = nullptr;
            if (lhsTensor)
            {
                lp = tensorElemPtr(lhsPtr, elem, total, i, false);
                lv = getNewRegId();
                insert(createLoadInst(elem, lp, lv));
            }
            if (rhsTensor)
            {
                rp = tensorElemPtr(rhsPtr, elem, total, i, false);
                rv = getNewRegId();
                insert(createLoadInst(elem, rp, rv));
            }
            size_t r = getNewRegId();
            if (isFloat) insert(createArithmeticF32Inst(op, lv, rv, r));
            else insert(createArithmeticI32Inst(op, lv, rv, r));
            insert(createStoreInst(elem, r, tensorElemPtr(dst, elem, total, i, false)));
        });

        tensorVals[&node] = dst;
    }

    // 矩阵乘 C = A @ B：三重循环 i,j,k，累加器放入口块
    void ASTCodeGen::handleTensorMatmul(
        FE::AST::BinaryExpr& node, FE::AST::ExprNode& lhs, FE::AST::ExprNode& rhs, Module* m)
    {
         // ① 算 A、B 的首地址
        apply(*this, lhs, m);
        Operand* aPtr = tensorVals.at(&lhs);
        apply(*this, rhs, m);
        Operand* bPtr = tensorVals.at(&rhs);
// ② 取出 M、N、P
        const auto& A = lhs.tensorDims;  // {M, N}
        const auto& B = rhs.tensorDims;  // {N, P}
        size_t M = A[0], N = A[1], P = B[1];
// ③ 结果类型、临时张量 {M,P}
        auto     elem = convert(tensorElem(node.attr.val.value.type));
        bool     isF  = elem == DataType::F32;
        Operand* cPtr = newTensorTemp({static_cast<int>(M), static_cast<int>(P)}, elem);

        // 累加器（每个 (i,j) 清零后累加 k 轮）
        size_t acc = getNewRegId();
        curFunc->getBlock(0)->insertFront(createAllocaInst(elem, acc));
 // ⑤ 三层循环 i -> j -> k
        emitCountedLoop(M, [&](size_t i) {
            emitCountedLoop(P, [&](size_t j) {
                // 每个输出元素先清零
                if (isF)
                    insert(createStoreInst(elem, getImmeF32Operand(0.0f), getRegOperand(acc)));
                else
                    insert(createStoreInst(elem, getImmeI32Operand(0), getRegOperand(acc)));

                // k 循环：A[i*N+k] * B[k*P+j] 累加到 acc ：C[i][j] += A[i][k] * B[k][j]
                emitCountedLoop(N, [&](size_t k) {
                     // idxA = i * N + k
                    size_t iN = getNewRegId();
                    insert(createArithmeticI32Inst_ImmeLeft(Operator::MUL, static_cast<int>(N), i, iN));
                    size_t idxA = getNewRegId();
                    insert(createArithmeticI32Inst(Operator::ADD, iN, k, idxA));
// idxB = k * P + j
                    size_t kP = getNewRegId();
                    insert(createArithmeticI32Inst_ImmeLeft(Operator::MUL, static_cast<int>(P), k, kP));
                    size_t idxB = getNewRegId();
                    insert(createArithmeticI32Inst(Operator::ADD, kP, j, idxB));
//取出对应张量ab的值
                    Operand* ap = tensorElemPtr(aPtr, elem, tensorSize(A), idxA, false);
                    Operand* bp = tensorElemPtr(bPtr, elem, tensorSize(B), idxB, false);
                    size_t   av = getNewRegId();
                    size_t   bv = getNewRegId();
                    insert(createLoadInst(elem, ap, av));
                    insert(createLoadInst(elem, bp, bv));
                    //相乘然后再根据是否浮点x再加到累加器
                    size_t prod = getNewRegId();
                    if (isF) insert(createArithmeticF32Inst(Operator::FMUL, av, bv, prod));
                    else insert(createArithmeticI32Inst(Operator::MUL, av, bv, prod));

                    size_t cur = getNewRegId();
                    insert(createLoadInst(elem, getRegOperand(acc), cur));
                    size_t sum = getNewRegId();
                    if (isF) insert(createArithmeticF32Inst(Operator::FADD, cur, prod, sum));
                    else insert(createArithmeticI32Inst(Operator::ADD, cur, prod, sum));
                    insert(createStoreInst(elem, sum, getRegOperand(acc)));
                });

                // 把 acc 写到 C[i*P+j]
                size_t iP = getNewRegId();
                insert(createArithmeticI32Inst_ImmeLeft(Operator::MUL, static_cast<int>(P), i, iP));
                size_t idxC = getNewRegId();
                insert(createArithmeticI32Inst(Operator::ADD, iP, j, idxC));
                size_t v = getNewRegId();
                insert(createLoadInst(elem, getRegOperand(acc), v));
                insert(createStoreInst(elem, v, tensorElemPtr(cPtr, elem, M * P, idxC, false)));
            });
        });

        tensorVals[&node] = cPtr;
    }
}  // namespace ME
