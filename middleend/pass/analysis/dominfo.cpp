#include <middleend/pass/analysis/dominfo.h>
#include <middleend/pass/analysis/analysis_manager.h>
#include <middleend/pass/analysis/cfg.h>
#include <dom_analyzer.h>

/*
 * 文件目的：
 * DomInfo 是支配分析结果的“包装 + 缓存”层，真正的支配树算法在
 * utils/dom_analyser.cpp 的 DomAnalyzer 中。
 *
 * 调用关系：
 *   mem2reg / GVN-GCM
 *     -> Analysis::AM.get<DomInfo>()
 *       -> DomInfo::build(CFG)
 *         -> DomAnalyzer::solve(graph, entry, reverse)
 *           -> DomAnalyzer::build(...)
 *
 * DomInfo 负责：
 *   1. 把 CFG 转换成整数邻接表；
 *   2. 指定分析入口；
 *   3. 调用 DomAnalyzer 计算结果；
 *   4. 通过 Analysis Manager 缓存结果，供多个 Pass 共用。
 */
namespace ME::Analysis
{
    // 目的：创建真正执行支配计算的 DomAnalyzer 对象。
    DomInfo::DomInfo() { domAnalyzer = new DomAnalyzer(); }

    // 目的：DomInfo 析构时释放其持有的 DomAnalyzer。
    DomInfo::~DomInfo() { delete domAnalyzer; }

    // 目的：根据 CFG 重新构建支配分析结果。
    // 流程：
    //   1. 清空上一次结果；
    //   2. 收集出口块（为后支配预留，当前正向支配暂未使用）；
    //   3. 把 CFG 的 G_id 转成 vector<vector<int>> 图；
    //   4. 入口固定为 Block0，调用 DomAnalyzer::solve 做正向支配。
    void DomInfo::build(CFG& cfg)
    {
        // 防止同一 DomInfo 被重复 build 时残留旧数据。
        domAnalyzer->clear();

        // 收集所有以 RET 结束的块，作为 exitPoints。
        // 当前 solve(..., false) 只做正向支配，所以 exitPoints 暂时未使用；
        // 如果以后要计算后支配，可以把它传给 solve 并令 reverse=true。
        std::vector<int> exitPoints;
        for (auto& [blockId, block] : cfg.id2block)
        {
            for (auto* inst : block->insts)
            {
                if (!inst->isTerminator()) continue;
                if (inst->opcode != ME::Operator::RET) continue;

                // 一个块只记录一次退出点。
                exitPoints.push_back((int)blockId);
                break;
            }
        }

        // 把 CFG 的 G_id 复制成 DomAnalyzer 需要的整数邻接表。
        // graph_int[u] 保存块 u 的所有后继块编号。
        std::vector<std::vector<int>> graph_int;
        graph_int.resize(cfg.G_id.size());
        for (size_t i = 0; i < cfg.G_id.size(); ++i)
        {
            for (size_t successor : cfg.G_id[i]) graph_int[i].push_back((int)successor);
        }

        // 当前项目的入口固定为 Block0。
        std::vector<int> entryPoints = {0};

        // 计算正向支配：
        //   entryPoints = {0}
        //   reverse     = false
        // 结果保存在 domAnalyzer 的 dom_tree/dom_frontier/imm_dom 中。
        domAnalyzer->solve(graph_int, entryPoints, false);
    }

    // 目的：Analysis Manager 对 DomInfo 的特化构建/缓存入口。
    // 多个 Pass 调用 AM.get<DomInfo>(func) 时，第一次构建，之后直接复用缓存。
    template <>
    DomInfo* Manager::get<DomInfo>(Function& func)
    {
        // 1. 先查缓存：如果该函数已经算过 DomInfo，直接返回。
        if (auto* cached = getCached<DomInfo>(func)) return cached;

        // 2. 获取 CFG；如果 CFG 尚未构建，这一步会先构建 CFG。
        auto* cfg = get<CFG>(func);

        // 3. 新建 DomInfo，并用当前 CFG 构建支配分析结果。
        auto* domInfo = new DomInfo();
        domInfo->build(*cfg);

        // 4. 缓存到 Analysis Manager，供后续 Pass 共用。
        cache<DomInfo>(func, domInfo);
        return domInfo;
    }
}  // namespace ME::Analysis
