#include <middleend/pass/util/use_def.h>

#include <algorithm>
#include <deque>

namespace ME
{
    std::vector<Operand*> getInstructionOperands(Instruction* inst)
    {
        std::vector<Operand*> ops;

        switch (inst->opcode)
        {
            case Operator::LOAD:
            {
                auto* load = static_cast<LoadInst*>(inst);
                if (load->ptr) ops.push_back(load->ptr);
                break;
            }
            case Operator::STORE:
            {
                auto* store = static_cast<StoreInst*>(inst);
                if (store->val) ops.push_back(store->val);
                if (store->ptr) ops.push_back(store->ptr);
                break;
            }
            case Operator::ADD:
            case Operator::SUB:
            case Operator::MUL:
            case Operator::DIV:
            case Operator::MOD:
            case Operator::FADD:
            case Operator::FSUB:
            case Operator::FMUL:
            case Operator::FDIV:
            case Operator::BITXOR:
            case Operator::BITAND:
            case Operator::SHL:
            case Operator::ASHR:
            case Operator::LSHR:
            {
                auto* arith = static_cast<ArithmeticInst*>(inst);
                if (arith->lhs) ops.push_back(arith->lhs);
                if (arith->rhs) ops.push_back(arith->rhs);
                break;
            }
            case Operator::ICMP:
            {
                auto* cmp = static_cast<IcmpInst*>(inst);
                if (cmp->lhs) ops.push_back(cmp->lhs);
                if (cmp->rhs) ops.push_back(cmp->rhs);
                break;
            }
            case Operator::FCMP:
            {
                auto* cmp = static_cast<FcmpInst*>(inst);
                if (cmp->lhs) ops.push_back(cmp->lhs);
                if (cmp->rhs) ops.push_back(cmp->rhs);
                break;
            }
            case Operator::BR_COND:
            {
                auto* br = static_cast<BrCondInst*>(inst);
                if (br->cond) ops.push_back(br->cond);
                break;
            }
            case Operator::BR_UNCOND:
            {
                // target 是标签，不作为值使用
                break;
            }
            case Operator::RET:
            {
                auto* ret = static_cast<RetInst*>(inst);
                if (ret->res) ops.push_back(ret->res);
                break;
            }
            case Operator::CALL:
            {
                auto* call = static_cast<CallInst*>(inst);
                for (auto& [type, arg] : call->args)
                {
                    (void)type;
                    if (arg) ops.push_back(arg);
                }
                break;
            }
            case Operator::GETELEMENTPTR:
            {
                auto* gep = static_cast<GEPInst*>(inst);
                if (gep->basePtr) ops.push_back(gep->basePtr);
                for (auto* idx : gep->idxs)
                    if (idx) ops.push_back(idx);
                break;
            }
            case Operator::PHI:
            {
                auto* phi = static_cast<PhiInst*>(inst);
                for (auto& [label, value] : phi->incomingVals)
                {
                    (void)label;
                    if (value) ops.push_back(value);
                }
                break;
            }
            case Operator::ZEXT:
            {
                auto* zext = static_cast<ZextInst*>(inst);
                if (zext->src) ops.push_back(zext->src);
                break;
            }
            case Operator::SITOFP:
            {
                auto* cvt = static_cast<SI2FPInst*>(inst);
                if (cvt->src) ops.push_back(cvt->src);
                break;
            }
            case Operator::FPTOSI:
            {
                auto* cvt = static_cast<FP2SIInst*>(inst);
                if (cvt->src) ops.push_back(cvt->src);
                break;
            }
            default: break;
        }

        return ops;
    }

    void buildUseMap(Function& function, UseMap& uses)
    {
        uses.clear();
        for (auto& [blockId, block] : function.blocks)
        {
            (void)blockId;
            for (auto* inst : block->insts)
                for (auto* op : getInstructionOperands(inst)) uses[op].push_back(inst);
        }
    }

    static void replaceOperand(Instruction* inst, Operand* from, Operand* to)
    {
        switch (inst->opcode)
        {
            case Operator::LOAD:
            {
                auto* load = static_cast<LoadInst*>(inst);
                if (load->ptr == from) load->ptr = to;
                break;
            }
            case Operator::STORE:
            {
                auto* store = static_cast<StoreInst*>(inst);
                if (store->val == from) store->val = to;
                if (store->ptr == from) store->ptr = to;
                break;
            }
            case Operator::ADD:
            case Operator::SUB:
            case Operator::MUL:
            case Operator::DIV:
            case Operator::MOD:
            case Operator::FADD:
            case Operator::FSUB:
            case Operator::FMUL:
            case Operator::FDIV:
            case Operator::BITXOR:
            case Operator::BITAND:
            case Operator::SHL:
            case Operator::ASHR:
            case Operator::LSHR:
            {
                auto* arith = static_cast<ArithmeticInst*>(inst);
                if (arith->lhs == from) arith->lhs = to;
                if (arith->rhs == from) arith->rhs = to;
                break;
            }
            case Operator::ICMP:
            {
                auto* cmp = static_cast<IcmpInst*>(inst);
                if (cmp->lhs == from) cmp->lhs = to;
                if (cmp->rhs == from) cmp->rhs = to;
                break;
            }
            case Operator::FCMP:
            {
                auto* cmp = static_cast<FcmpInst*>(inst);
                if (cmp->lhs == from) cmp->lhs = to;
                if (cmp->rhs == from) cmp->rhs = to;
                break;
            }
            case Operator::BR_COND:
            {
                auto* br = static_cast<BrCondInst*>(inst);
                if (br->cond == from) br->cond = to;
                break;
            }
            case Operator::RET:
            {
                auto* ret = static_cast<RetInst*>(inst);
                if (ret->res == from) ret->res = to;
                break;
            }
            case Operator::CALL:
            {
                auto* call = static_cast<CallInst*>(inst);
                for (auto& [type, arg] : call->args)
                {
                    (void)type;
                    if (arg == from) arg = to;
                }
                break;
            }
            case Operator::GETELEMENTPTR:
            {
                auto* gep = static_cast<GEPInst*>(inst);
                if (gep->basePtr == from) gep->basePtr = to;
                for (auto*& idx : gep->idxs)
                    if (idx == from) idx = to;
                break;
            }
            case Operator::PHI:
            {
                auto* phi = static_cast<PhiInst*>(inst);
                for (auto& [label, value] : phi->incomingVals)
                {
                    (void)label;
                    if (value == from) value = to;
                }
                break;
            }
            case Operator::ZEXT:
            {
                auto* zext = static_cast<ZextInst*>(inst);
                if (zext->src == from) zext->src = to;
                break;
            }
            case Operator::SITOFP:
            {
                auto* cvt = static_cast<SI2FPInst*>(inst);
                if (cvt->src == from) cvt->src = to;
                break;
            }
            case Operator::FPTOSI:
            {
                auto* cvt = static_cast<FP2SIInst*>(inst);
                if (cvt->src == from) cvt->src = to;
                break;
            }
            default: break;
        }
    }

    void replaceAllUses(Function& function, Operand* from, Operand* to)
    {
        if (!from || !to || from == to) return;

        for (auto& [blockId, block] : function.blocks)
        {
            (void)blockId;
            for (auto* inst : block->insts) replaceOperand(inst, from, to);
        }
    }

    void eraseInstructions(Function& function, const std::set<Instruction*>& dead)
    {
        if (dead.empty()) return;

        for (auto& [blockId, block] : function.blocks)
        {
            (void)blockId;
            std::deque<Instruction*> kept;
            for (auto* inst : block->insts)
            {
                if (dead.count(inst))
                    delete inst;
                else
                    kept.push_back(inst);
            }
            block->insts.swap(kept);
        }
    }

    bool hasSideEffect(Instruction* inst)
    {
        switch (inst->opcode)
        {
            case Operator::STORE:
            case Operator::CALL:
            case Operator::RET:
            case Operator::BR_COND:
            case Operator::BR_UNCOND: return true;
            default: return false;
        }
    }
}  // namespace ME
