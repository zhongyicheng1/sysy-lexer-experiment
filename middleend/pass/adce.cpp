#include <middleend/pass/adce.h>

#include <middleend/pass/util/use_def.h>
#include <middleend/module/ir_function.h>
#include <middleend/module/ir_block.h>
#include <middleend/module/ir_instruction.h>

#include <map>
#include <set>
#include <vector>

namespace ME
{
    void ADCEPass::runOnFunction(Function& function)
    {
        // 结果操作数 -> 定义它的指令
        std::map<Operand*, Instruction*> defs;
        for (auto& [blockId, block] : function.blocks)
        {
            (void)blockId;
            for (auto* inst : block->insts)
            {
                switch (inst->opcode)
                {
                    case Operator::LOAD: defs[static_cast<LoadInst*>(inst)->res] = inst; break;
                    case Operator::ALLOCA: defs[static_cast<AllocaInst*>(inst)->res] = inst; break;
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
                        defs[static_cast<ArithmeticInst*>(inst)->res] = inst;
                        break;
                    case Operator::ICMP: defs[static_cast<IcmpInst*>(inst)->res] = inst; break;
                    case Operator::FCMP: defs[static_cast<FcmpInst*>(inst)->res] = inst; break;
                    case Operator::GETELEMENTPTR: defs[static_cast<GEPInst*>(inst)->res] = inst; break;
                    case Operator::CALL:
                    {
                        auto* call = static_cast<CallInst*>(inst);
                        if (call->res) defs[call->res] = inst;
                        break;
                    }
                    case Operator::PHI: defs[static_cast<PhiInst*>(inst)->res] = inst; break;
                    case Operator::ZEXT: defs[static_cast<ZextInst*>(inst)->dest] = inst; break;
                    case Operator::SITOFP: defs[static_cast<SI2FPInst*>(inst)->dest] = inst; break;
                    case Operator::FPTOSI: defs[static_cast<FP2SIInst*>(inst)->dest] = inst; break;
                    default: break;
                }
            }
        }

        std::set<Instruction*> live;
        std::vector<Instruction*> worklist;

        auto markLive = [&](Instruction* inst) {
            if (!inst) return;
            if (live.insert(inst).second) worklist.push_back(inst);
        };

        for (auto& [blockId, block] : function.blocks)
        {
            (void)blockId;
            for (auto* inst : block->insts)
                if (hasSideEffect(inst)) markLive(inst);
        }

        while (!worklist.empty())
        {
            Instruction* inst = worklist.back();
            worklist.pop_back();

            for (auto* op : getInstructionOperands(inst))
            {
                auto it = defs.find(op);
                if (it != defs.end()) markLive(it->second);
            }
        }

        std::set<Instruction*> dead;
        for (auto& [blockId, block] : function.blocks)
        {
            (void)blockId;
            for (auto* inst : block->insts)
                if (!live.count(inst)) dead.insert(inst);
        }

        eraseInstructions(function, dead);
    }
}  // namespace ME
