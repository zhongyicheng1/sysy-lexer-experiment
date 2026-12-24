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
    // 目的：跨基本块删除没有副作用、结果也没有被使用的纯指令。
    // 流程：先建立“结果 -> 定义指令”的表；从 store/call/ret/br 等活跃根出发，
    //       沿操作数反向标记所有仍然活跃的定义；最后删除未标记的指令。
    void ADCEPass::runOnFunction(Function& function)
    {
        // 第一步：结果操作数 -> 定义它的指令，供反向追溯使用。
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

        // 第二步：活跃集合和反向标记 worklist。
        std::set<Instruction*> live;
        std::vector<Instruction*> worklist;

        auto markLive = [&](Instruction* inst) {
            if (!inst) return;
            if (live.insert(inst).second) worklist.push_back(inst);
        };

        // 活跃根：有副作用的指令不能因为结果没人用就删除。
        for (auto& [blockId, block] : function.blocks)
        {
            (void)blockId;
            for (auto* inst : block->insts)
                if (hasSideEffect(inst)) markLive(inst);
        }

        // 从活跃指令反向追踪：它使用的操作数如果由某条指令定义，
        // 那么那条定义指令也必须保持活跃。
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

        // 没有被反向标记到的指令就是死代码。
        std::set<Instruction*> dead;
        for (auto& [blockId, block] : function.blocks)
        {
            (void)blockId;
            for (auto* inst : block->insts)
                if (!live.count(inst)) dead.insert(inst);
        }

        // 批量删除，避免在遍历 deque 时直接删除元素。
        eraseInstructions(function, dead);
    }
}  // namespace ME
