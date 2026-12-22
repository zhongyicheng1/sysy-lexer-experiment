#include <middleend/visitor/codegen/ast_codegen.h>

namespace ME
{
    namespace
    {
        std::array<DataType, FE::AST::maxTypeIdx + 1> at2dt = []() {
            std::array<DataType, FE::AST::maxTypeIdx + 1> ret{};
            ret.fill(DataType::UNK);

            ret[static_cast<size_t>(FE::AST::Type_t::UNK)]   = DataType::UNK;
            ret[static_cast<size_t>(FE::AST::Type_t::VOID)]  = DataType::VOID;
            ret[static_cast<size_t>(FE::AST::Type_t::BOOL)]  = DataType::I1;
            ret[static_cast<size_t>(FE::AST::Type_t::INT)]   = DataType::I32;
            ret[static_cast<size_t>(FE::AST::Type_t::LL)]    = DataType::I32;  // treat as I32
            ret[static_cast<size_t>(FE::AST::Type_t::FLOAT)] = DataType::F32;

            return ret;
        }();
    }  // namespace

    DataType ASTCodeGen::convert(FE::AST::Type* at)
    {
        if (!at) return DataType::UNK;
        if (at->getTypeGroup() == FE::AST::TypeGroup::POINTER) return DataType::PTR;
        return at2dt[static_cast<size_t>(at->getBaseType())];
    }

    DataType ASTCodeGen::typeOfLValue(FE::AST::LeftValExpr& node)
    {
        if (!node.entry) return DataType::I32;

        FE::AST::VarAttr* attr = lookupVar(node.entry);
        bool              hasIndex = node.indices && !node.indices->empty();

        if (!attr)
        {
            // 退回到语义检查器可能已经写在节点上的类型
            if (node.attr.val.value.type && node.attr.val.value.type != FE::AST::voidType &&
                node.attr.val.value.type->getBaseType() != FE::AST::Type_t::UNK)
                return convert(node.attr.val.value.type);
            return DataType::I32;
        }

        if (attr->type && attr->type->getTypeGroup() == FE::AST::TypeGroup::POINTER)
        {
            if (!hasIndex) return DataType::PTR;
            // 指针形参指向的元素秩为 1 + arrayDims.size()
            if (node.indices->size() >= attr->arrayDims.size() + 1) return elementType(*attr);
            return DataType::PTR;
        }

        if (!attr->arrayDims.empty())
        {
            if (!hasIndex) return DataType::PTR;
            if (node.indices->size() >= attr->arrayDims.size()) return elementType(*attr);
            return DataType::PTR;
        }

        return elementType(*attr);
    }

    DataType ASTCodeGen::typeOf(FE::AST::ExprNode& node)
    {
        if (auto* lval = dynamic_cast<FE::AST::LeftValExpr*>(&node)) return typeOfLValue(*lval);

        if (auto* literal = dynamic_cast<FE::AST::LiteralExpr*>(&node)) return convert(literal->literal.type);

        if (auto* unary = dynamic_cast<FE::AST::UnaryExpr*>(&node))
        {
            DataType operand = typeOf(*unary->expr);
            if (unary->op == FE::AST::Operator::NOT) return DataType::I1;
            if (operand == DataType::I1 &&
                (unary->op == FE::AST::Operator::ADD || unary->op == FE::AST::Operator::SUB))
                return DataType::I32;
            return operand;
        }

        if (auto* binary = dynamic_cast<FE::AST::BinaryExpr*>(&node))
        {
            switch (binary->op)
            {
                case FE::AST::Operator::ASSIGN: return typeOf(*binary->lhs);
                case FE::AST::Operator::AND:
                case FE::AST::Operator::OR:
                case FE::AST::Operator::GT:
                case FE::AST::Operator::GE:
                case FE::AST::Operator::LT:
                case FE::AST::Operator::LE:
                case FE::AST::Operator::EQ:
                case FE::AST::Operator::NEQ: return DataType::I1;
                case FE::AST::Operator::BITOR:
                case FE::AST::Operator::BITAND: return DataType::I32;
                default: break;
            }

            DataType lhs = typeOf(*binary->lhs);
            DataType rhs = typeOf(*binary->rhs);
            if (lhs == DataType::F32 || rhs == DataType::F32) return DataType::F32;
            if (lhs == DataType::I32 || rhs == DataType::I32) return DataType::I32;
            return DataType::I1;
        }

        if (auto* call = dynamic_cast<FE::AST::CallExpr*>(&node))
        {
            DataType              ret = DataType::I32;
            std::vector<DataType> params;
            if (getCallSignature(call->func, ret, params)) return ret;
            return DataType::I32;
        }

        if (auto* comma = dynamic_cast<FE::AST::CommaExpr*>(&node))
        {
            if (!comma->exprs || comma->exprs->empty()) return DataType::I32;
            return typeOf(*(comma->exprs->back()));
        }

        return DataType::I32;
    }

    bool ASTCodeGen::evalConst(FE::AST::ExprNode& node, FE::AST::VarValue& value)
    {
        // 语义检查器已做常量折叠时直接使用
        if (node.attr.val.isConstexpr)
        {
            value = node.attr.val.value;
            return true;
        }

        if (auto* literal = dynamic_cast<FE::AST::LiteralExpr*>(&node))
        {
            value = literal->literal;
            return true;
        }

        if (auto* lval = dynamic_cast<FE::AST::LeftValExpr*>(&node))
        {
            if (lval->indices && !lval->indices->empty()) return false;

            for (auto it = constScopes.rbegin(); it != constScopes.rend(); ++it)
            {
                auto found = it->find(lval->entry);
                if (found != it->end())
                {
                    value = found->second;
                    return true;
                }
            }

            auto global = globalConsts.find(lval->entry);
            if (global != globalConsts.end())
            {
                value = global->second;
                return true;
            }

            return false;
        }

        if (auto* unary = dynamic_cast<FE::AST::UnaryExpr*>(&node))
        {
            FE::AST::VarValue operand;
            if (!evalConst(*unary->expr, operand)) return false;

            switch (unary->op)
            {
                case FE::AST::Operator::ADD:
                    value = operand;
                    return true;
                case FE::AST::Operator::SUB:
                    if (operand.type->getBaseType() == FE::AST::Type_t::FLOAT)
                        value = FE::AST::VarValue(-operand.getFloat());
                    else
                        value = FE::AST::VarValue(
                            static_cast<int>(-static_cast<long long>(operand.getInt())));
                    return true;
                case FE::AST::Operator::NOT: value = FE::AST::VarValue(!operand.getBool()); return true;
                default: return false;
            }
        }

        if (auto* binary = dynamic_cast<FE::AST::BinaryExpr*>(&node))
        {
            FE::AST::VarValue lhs;
            FE::AST::VarValue rhs;
            if (!evalConst(*binary->lhs, lhs) || !evalConst(*binary->rhs, rhs)) return false;

            bool isFloat = lhs.type->getBaseType() == FE::AST::Type_t::FLOAT ||
                           rhs.type->getBaseType() == FE::AST::Type_t::FLOAT;

            switch (binary->op)
            {
                case FE::AST::Operator::AND:
                    value = FE::AST::VarValue(lhs.getBool() && rhs.getBool());
                    return true;
                case FE::AST::Operator::OR:
                    value = FE::AST::VarValue(lhs.getBool() || rhs.getBool());
                    return true;
                case FE::AST::Operator::EQ:
                case FE::AST::Operator::NEQ:
                case FE::AST::Operator::GT:
                case FE::AST::Operator::GE:
                case FE::AST::Operator::LT:
                case FE::AST::Operator::LE:
                {
                    bool result = false;
                    if (isFloat)
                    {
                        float l = lhs.getFloat();
                        float r = rhs.getFloat();
                        switch (binary->op)
                        {
                            case FE::AST::Operator::EQ: result = l == r; break;
                            case FE::AST::Operator::NEQ: result = l != r; break;
                            case FE::AST::Operator::GT: result = l > r; break;
                            case FE::AST::Operator::GE: result = l >= r; break;
                            case FE::AST::Operator::LT: result = l < r; break;
                            case FE::AST::Operator::LE: result = l <= r; break;
                            default: break;
                        }
                    }
                    else
                    {
                        long long l = lhs.getLL();
                        long long r = rhs.getLL();
                        switch (binary->op)
                        {
                            case FE::AST::Operator::EQ: result = l == r; break;
                            case FE::AST::Operator::NEQ: result = l != r; break;
                            case FE::AST::Operator::GT: result = l > r; break;
                            case FE::AST::Operator::GE: result = l >= r; break;
                            case FE::AST::Operator::LT: result = l < r; break;
                            case FE::AST::Operator::LE: result = l <= r; break;
                            default: break;
                        }
                    }
                    value = FE::AST::VarValue(result);
                    return true;
                }
                case FE::AST::Operator::ASSIGN: return false;
                default: break;
            }

            if (isFloat)
            {
                float l = lhs.getFloat();
                float r = rhs.getFloat();
                switch (binary->op)
                {
                    case FE::AST::Operator::ADD: value = FE::AST::VarValue(l + r); return true;
                    case FE::AST::Operator::SUB: value = FE::AST::VarValue(l - r); return true;
                    case FE::AST::Operator::MUL: value = FE::AST::VarValue(l * r); return true;
                    case FE::AST::Operator::DIV:
                        if (r == 0.0f) return false;
                        value = FE::AST::VarValue(l / r);
                        return true;
                    default: return false;
                }
            }

            long long l = lhs.getLL();
            long long r = rhs.getLL();
            switch (binary->op)
            {
                case FE::AST::Operator::ADD: value = FE::AST::VarValue(static_cast<int>(l + r)); return true;
                case FE::AST::Operator::SUB: value = FE::AST::VarValue(static_cast<int>(l - r)); return true;
                case FE::AST::Operator::MUL: value = FE::AST::VarValue(static_cast<int>(l * r)); return true;
                case FE::AST::Operator::DIV:
                    if (r == 0) return false;
                    value = FE::AST::VarValue(static_cast<int>(l / r));
                    return true;
                case FE::AST::Operator::MOD:
                    if (r == 0) return false;
                    value = FE::AST::VarValue(static_cast<int>(l % r));
                    return true;
                case FE::AST::Operator::BITOR: value = FE::AST::VarValue(static_cast<int>(l | r)); return true;
                case FE::AST::Operator::BITAND: value = FE::AST::VarValue(static_cast<int>(l & r)); return true;
                default: return false;
            }
        }

        if (auto* comma = dynamic_cast<FE::AST::CommaExpr*>(&node))
        {
            if (!comma->exprs || comma->exprs->empty()) return false;
            return evalConst(*(comma->exprs->back()), value);
        }

        return false;
    }

    bool ASTCodeGen::evalConstInt(FE::AST::ExprNode& node, int& value)
    {
        FE::AST::VarValue result;
        if (!evalConst(node, result)) return false;
        value = result.getInt();
        return true;
    }

    std::vector<int> ASTCodeGen::evalDims(std::vector<FE::AST::ExprNode*>* dims)
    {
        std::vector<int> result;
        if (!dims) return result;

        for (auto* dim : *dims)
        {
            if (!dim) continue;
            int value = 0;
            if (!evalConstInt(*dim, value))
            {
                // 无法在编译期确定维度时退化为 1，避免后续 GEP/内存布局崩溃。
                // 合法 SysY 程序的数组维度一定是常量表达式，因此正常不会走到这里。
                value = 1;
            }
            if (value <= 0) value = 1;
            result.push_back(value);
        }
        return result;
    }

    size_t ASTCodeGen::convertValue(DataType from, DataType to, size_t reg)
    {
        if (from == to || to == DataType::UNK || to == DataType::VOID || from == DataType::VOID) return reg;

        // SysY 中没有指针与整数之间的隐式转换
        if (from == DataType::PTR || to == DataType::PTR) return reg;

        if (from == DataType::UNK) from = DataType::I32;

        std::list<Instruction*> insts = createTypeConvertInst(from, to, reg);
        for (auto* inst : insts) emit(inst);
        return getMaxReg();
    }

    struct UnaryOperators
    {
        static void addInt(ASTCodeGen* codegen, Block* block, size_t srcReg)
        {
            (void)codegen;
            (void)block;
            (void)srcReg;
        }
        static void subInt(ASTCodeGen* codegen, Block* block, size_t srcReg)
        {
            size_t          dest = codegen->getNewRegId();
            ArithmeticInst* neg  = codegen->createArithmeticI32Inst_ImmeLeft(Operator::SUB, 0, srcReg, dest);
            block->insert(neg);
        }
        static void notInt(ASTCodeGen* codegen, Block* block, size_t srcReg)
        {
            size_t    dest    = codegen->getNewRegId();
            IcmpInst* notInst = codegen->createIcmpInst_ImmeRight(ICmpOp::EQ, srcReg, 0, dest);
            block->insert(notInst);
        }

        static void addFloat(ASTCodeGen* codegen, Block* block, size_t srcReg)
        {
            (void)codegen;
            (void)block;
            (void)srcReg;
        }
        static void subFloat(ASTCodeGen* codegen, Block* block, size_t srcReg)
        {
            size_t          dest = codegen->getNewRegId();
            ArithmeticInst* neg  = codegen->createArithmeticF32Inst_ImmeLeft(Operator::FSUB, 0.0f, srcReg, dest);
            block->insert(neg);
        }
        static void notFloat(ASTCodeGen* codegen, Block* block, size_t srcReg)
        {
            size_t    dest    = codegen->getNewRegId();
            FcmpInst* notInst = codegen->createFcmpInst_ImmeRight(FCmpOp::OEQ, srcReg, 0.0f, dest);
            block->insert(notInst);
        }
    };

    struct BinaryOperators
    {
        static void addInt(ASTCodeGen* codegen, Block* block, size_t lhsReg, size_t rhsReg)
        {
            size_t          dest = codegen->getNewRegId();
            ArithmeticInst* add  = codegen->createArithmeticI32Inst(Operator::ADD, lhsReg, rhsReg, dest);
            block->insert(add);
        }
        static void subInt(ASTCodeGen* codegen, Block* block, size_t lhsReg, size_t rhsReg)
        {
            size_t          dest = codegen->getNewRegId();
            ArithmeticInst* sub  = codegen->createArithmeticI32Inst(Operator::SUB, lhsReg, rhsReg, dest);
            block->insert(sub);
        }
        static void mulInt(ASTCodeGen* codegen, Block* block, size_t lhsReg, size_t rhsReg)
        {
            size_t          dest = codegen->getNewRegId();
            ArithmeticInst* mul  = codegen->createArithmeticI32Inst(Operator::MUL, lhsReg, rhsReg, dest);
            block->insert(mul);
        }
        static void divInt(ASTCodeGen* codegen, Block* block, size_t lhsReg, size_t rhsReg)
        {
            size_t          dest = codegen->getNewRegId();
            ArithmeticInst* div  = codegen->createArithmeticI32Inst(Operator::DIV, lhsReg, rhsReg, dest);
            block->insert(div);
        }
        static void modInt(ASTCodeGen* codegen, Block* block, size_t lhsReg, size_t rhsReg)
        {
            size_t          dest = codegen->getNewRegId();
            ArithmeticInst* mod  = codegen->createArithmeticI32Inst(Operator::MOD, lhsReg, rhsReg, dest);
            block->insert(mod);
        }
        static void gtInt(ASTCodeGen* codegen, Block* block, size_t lhsReg, size_t rhsReg)
        {
            size_t    dest = codegen->getNewRegId();
            IcmpInst* gt   = codegen->createIcmpInst(ICmpOp::SGT, lhsReg, rhsReg, dest);
            block->insert(gt);
        }
        static void geInt(ASTCodeGen* codegen, Block* block, size_t lhsReg, size_t rhsReg)
        {
            size_t    dest = codegen->getNewRegId();
            IcmpInst* ge   = codegen->createIcmpInst(ICmpOp::SGE, lhsReg, rhsReg, dest);
            block->insert(ge);
        }
        static void ltInt(ASTCodeGen* codegen, Block* block, size_t lhsReg, size_t rhsReg)
        {
            size_t    dest = codegen->getNewRegId();
            IcmpInst* lt   = codegen->createIcmpInst(ICmpOp::SLT, lhsReg, rhsReg, dest);
            block->insert(lt);
        }
        static void leInt(ASTCodeGen* codegen, Block* block, size_t lhsReg, size_t rhsReg)
        {
            size_t    dest = codegen->getNewRegId();
            IcmpInst* le   = codegen->createIcmpInst(ICmpOp::SLE, lhsReg, rhsReg, dest);
            block->insert(le);
        }
        static void eqInt(ASTCodeGen* codegen, Block* block, size_t lhsReg, size_t rhsReg)
        {
            size_t    dest = codegen->getNewRegId();
            IcmpInst* eq   = codegen->createIcmpInst(ICmpOp::EQ, lhsReg, rhsReg, dest);
            block->insert(eq);
        }
        static void neqInt(ASTCodeGen* codegen, Block* block, size_t lhsReg, size_t rhsReg)
        {
            size_t    dest = codegen->getNewRegId();
            IcmpInst* neq  = codegen->createIcmpInst(ICmpOp::NE, lhsReg, rhsReg, dest);
            block->insert(neq);
        }
        static void bitAndInt(ASTCodeGen* codegen, Block* block, size_t lhsReg, size_t rhsReg)
        {
            size_t          dest = codegen->getNewRegId();
            ArithmeticInst* band = codegen->createArithmeticI32Inst(Operator::BITAND, lhsReg, rhsReg, dest);
            block->insert(band);
        }
        static void bitOrInt(ASTCodeGen* codegen, Block* block, size_t lhsReg, size_t rhsReg)
        {
            // 没有直接的 bitwise or opcode，用 De Morgan 定律实现：a|b = ~(~a & ~b)
            size_t notA = codegen->getNewRegId();
            block->insert(new ArithmeticInst(Operator::BITXOR, DataType::I32, getRegOperand(lhsReg),
                getImmeI32Operand(-1), getRegOperand(notA)));

            size_t notB = codegen->getNewRegId();
            block->insert(new ArithmeticInst(Operator::BITXOR, DataType::I32, getRegOperand(rhsReg),
                getImmeI32Operand(-1), getRegOperand(notB)));

            size_t andReg = codegen->getNewRegId();
            block->insert(new ArithmeticInst(Operator::BITAND, DataType::I32, getRegOperand(notA),
                getRegOperand(notB), getRegOperand(andReg)));

            size_t dest = codegen->getNewRegId();
            block->insert(new ArithmeticInst(Operator::BITXOR, DataType::I32, getRegOperand(andReg),
                getImmeI32Operand(-1), getRegOperand(dest)));
        }

        static void addFloat(ASTCodeGen* codegen, Block* block, size_t lhsReg, size_t rhsReg)
        {
            size_t          dest = codegen->getNewRegId();
            ArithmeticInst* add  = codegen->createArithmeticF32Inst(Operator::FADD, lhsReg, rhsReg, dest);
            block->insert(add);
        }
        static void subFloat(ASTCodeGen* codegen, Block* block, size_t lhsReg, size_t rhsReg)
        {
            size_t          dest = codegen->getNewRegId();
            ArithmeticInst* sub  = codegen->createArithmeticF32Inst(Operator::FSUB, lhsReg, rhsReg, dest);
            block->insert(sub);
        }
        static void mulFloat(ASTCodeGen* codegen, Block* block, size_t lhsReg, size_t rhsReg)
        {
            size_t          dest = codegen->getNewRegId();
            ArithmeticInst* mul  = codegen->createArithmeticF32Inst(Operator::FMUL, lhsReg, rhsReg, dest);
            block->insert(mul);
        }
        static void divFloat(ASTCodeGen* codegen, Block* block, size_t lhsReg, size_t rhsReg)
        {
            size_t          dest = codegen->getNewRegId();
            ArithmeticInst* div  = codegen->createArithmeticF32Inst(Operator::FDIV, lhsReg, rhsReg, dest);
            block->insert(div);
        }
        static void modFloat(ASTCodeGen* codegen, Block* block, size_t lhsReg, size_t rhsReg)
        {
            (void)codegen;
            (void)block;
            (void)lhsReg;
            (void)rhsReg;
            ERROR("Float modulo not supported");
        }
        static void gtFloat(ASTCodeGen* codegen, Block* block, size_t lhsReg, size_t rhsReg)
        {
            size_t    dest = codegen->getNewRegId();
            FcmpInst* gt   = codegen->createFcmpInst(FCmpOp::OGT, lhsReg, rhsReg, dest);
            block->insert(gt);
        }
        static void geFloat(ASTCodeGen* codegen, Block* block, size_t lhsReg, size_t rhsReg)
        {
            size_t    dest = codegen->getNewRegId();
            FcmpInst* ge   = codegen->createFcmpInst(FCmpOp::OGE, lhsReg, rhsReg, dest);
            block->insert(ge);
        }
        static void ltFloat(ASTCodeGen* codegen, Block* block, size_t lhsReg, size_t rhsReg)
        {
            size_t    dest = codegen->getNewRegId();
            FcmpInst* lt   = codegen->createFcmpInst(FCmpOp::OLT, lhsReg, rhsReg, dest);
            block->insert(lt);
        }
        static void leFloat(ASTCodeGen* codegen, Block* block, size_t lhsReg, size_t rhsReg)
        {
            size_t    dest = codegen->getNewRegId();
            FcmpInst* le   = codegen->createFcmpInst(FCmpOp::OLE, lhsReg, rhsReg, dest);
            block->insert(le);
        }
        static void eqFloat(ASTCodeGen* codegen, Block* block, size_t lhsReg, size_t rhsReg)
        {
            size_t    dest = codegen->getNewRegId();
            FcmpInst* eq   = codegen->createFcmpInst(FCmpOp::OEQ, lhsReg, rhsReg, dest);
            block->insert(eq);
        }
        static void neqFloat(ASTCodeGen* codegen, Block* block, size_t lhsReg, size_t rhsReg)
        {
            size_t    dest = codegen->getNewRegId();
            FcmpInst* neq  = codegen->createFcmpInst(FCmpOp::ONE, lhsReg, rhsReg, dest);
            block->insert(neq);
        }
    };

    void ASTCodeGen::handleUnaryCalc(FE::AST::ExprNode& node, FE::AST::Operator uop, Block* block, Module* m)
    {
        using UnaryOpFunc                                           = void (*)(ASTCodeGen*, Block*, size_t);
        static std::map<FE::AST::Operator, UnaryOpFunc> unaryIntOps = {
            {FE::AST::Operator::ADD, UnaryOperators::addInt},
            {FE::AST::Operator::SUB, UnaryOperators::subInt},
            {FE::AST::Operator::NOT, UnaryOperators::notInt},
        };
        static std::map<FE::AST::Operator, UnaryOpFunc> unaryFloatOps = {
            {FE::AST::Operator::ADD, UnaryOperators::addFloat},
            {FE::AST::Operator::SUB, UnaryOperators::subFloat},
            {FE::AST::Operator::NOT, UnaryOperators::notFloat},
        };

        (void)block;
        emitExpr(node, m);
        size_t srcReg = lastReg;

        DataType srcType = typeOf(node);
        Block*   cur     = curBlock;

        if (srcType == DataType::I1)
        {
            srcReg  = convertValue(srcType, DataType::I32, srcReg);
            srcType = DataType::I32;
            cur     = curBlock;
        }

        ASSERT(srcType == DataType::I32 || srcType == DataType::F32 || srcType == DataType::I1);

        UnaryOpFunc opFunc = nullptr;
        if (srcType == DataType::I32)
            opFunc = unaryIntOps[uop];
        else if (srcType == DataType::F32)
            opFunc = unaryFloatOps[uop];
        else
            ERROR("Unary op type not supported");

        if (!opFunc) ERROR("Unary op not supported");

        opFunc(this, cur, srcReg);
        lastReg = getMaxReg();
    }

    DataType promoteType(DataType t1, DataType t2)
    {
        if (t1 == DataType::F32 || t2 == DataType::F32) return DataType::F32;
        if (t1 == DataType::I32 || t2 == DataType::I32) return DataType::I32;
        return DataType::I1;
    }

    void ASTCodeGen::handleBinaryCalc(
        FE::AST::ExprNode& lhs, FE::AST::ExprNode& rhs, FE::AST::Operator bop, Block* block, Module* m)
    {
        using BinaryOpFunc                                            = void (*)(ASTCodeGen*, Block*, size_t, size_t);
        static std::map<FE::AST::Operator, BinaryOpFunc> binaryIntOps = {
            {FE::AST::Operator::ADD, BinaryOperators::addInt},
            {FE::AST::Operator::SUB, BinaryOperators::subInt},
            {FE::AST::Operator::MUL, BinaryOperators::mulInt},
            {FE::AST::Operator::DIV, BinaryOperators::divInt},
            {FE::AST::Operator::MOD, BinaryOperators::modInt},
            {FE::AST::Operator::GT, BinaryOperators::gtInt},
            {FE::AST::Operator::GE, BinaryOperators::geInt},
            {FE::AST::Operator::LT, BinaryOperators::ltInt},
            {FE::AST::Operator::LE, BinaryOperators::leInt},
            {FE::AST::Operator::EQ, BinaryOperators::eqInt},
            {FE::AST::Operator::NEQ, BinaryOperators::neqInt},
            {FE::AST::Operator::BITAND, BinaryOperators::bitAndInt},
            {FE::AST::Operator::BITOR, BinaryOperators::bitOrInt},
        };
        static std::map<FE::AST::Operator, BinaryOpFunc> binaryFloatOps = {
            {FE::AST::Operator::ADD, BinaryOperators::addFloat},
            {FE::AST::Operator::SUB, BinaryOperators::subFloat},
            {FE::AST::Operator::MUL, BinaryOperators::mulFloat},
            {FE::AST::Operator::DIV, BinaryOperators::divFloat},
            {FE::AST::Operator::MOD, BinaryOperators::modFloat},
            {FE::AST::Operator::GT, BinaryOperators::gtFloat},
            {FE::AST::Operator::GE, BinaryOperators::geFloat},
            {FE::AST::Operator::LT, BinaryOperators::ltFloat},
            {FE::AST::Operator::LE, BinaryOperators::leFloat},
            {FE::AST::Operator::EQ, BinaryOperators::eqFloat},
            {FE::AST::Operator::NEQ, BinaryOperators::neqFloat},
        };

        (void)block;
        emitExpr(lhs, m);
        size_t   lhsReg  = lastReg;
        DataType lhsType = typeOf(lhs);

        emitExpr(rhs, m);
        size_t   rhsReg  = lastReg;
        DataType rhsType = typeOf(rhs);

        Block* cur = curBlock;

        ASSERT(lhsType == DataType::I1 || lhsType == DataType::I32 || lhsType == DataType::F32);
        ASSERT(rhsType == DataType::I1 || rhsType == DataType::I32 || rhsType == DataType::F32);
        DataType pType = promoteType(lhsType, rhsType);

        if (pType == DataType::I1)
        {
            lhsReg = convertValue(lhsType, DataType::I32, lhsReg);
            rhsReg = convertValue(rhsType, DataType::I32, rhsReg);
            pType  = DataType::I32;
            cur    = curBlock;
        }
        else
        {
            if (lhsType != pType)
            {
                lhsReg = convertValue(lhsType, pType, lhsReg);
                cur    = curBlock;
            }
            if (rhsType != pType)
            {
                rhsReg = convertValue(rhsType, pType, rhsReg);
                cur    = curBlock;
            }
        }

        BinaryOpFunc opFunc = nullptr;
        if (pType == DataType::I32)
            opFunc = binaryIntOps[bop];
        else if (pType == DataType::F32)
            opFunc = binaryFloatOps[bop];
        else
            ERROR("Binary op type not supported");

        if (!opFunc) ERROR("Binary op not supported");
        opFunc(this, cur, lhsReg, rhsReg);
        lastReg = getMaxReg();
    }
}  // namespace ME
