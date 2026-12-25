#include <dom_analyzer.h>
#include <debug.h>
#include <cassert>
#include <functional>
#include <algorithm>

/*
 * 支配分析实现说明
 *
 * 本文件为框架提供的 DomAnalyzer 补全实现。为了适配当前项目的 CFG 规模，
 * 这里使用“RPO + Cooper 迭代法”求直接支配者，再根据 idom 链求支配边界：
 * - RPO：对 CFG 的迭代 DFS 后序数组反转，入口在前；
 * - idom：反复对每个块求前驱 idom 的最近公共祖先，直到收敛；
 * - 支配树：以 idom 为父节点建立 children；
 * - 支配边界：对每个多前驱块 b，沿每个前驱的 idom 链向上，直到 idom[b]，
 *   途中的块都把 b 加入自己的 frontier。
 *
 * solve() 为了兼容多入口/后支配，会在图外增加一个虚拟入口；
 * build() 计算完成后会把虚拟入口从 dom_tree/imm_dom/dom_frontier 中移除，
 * 并把真实入口的 idom 指向自己。
 */
/*vector<int> imm_dom;               直接支配者
vector<vector<int>> dom_tree;       支配树：节点 -> 孩子
vector<vector<int>> dom_frontier;   支配边界*/
using namespace std;

DomAnalyzer::DomAnalyzer() {}

void DomAnalyzer::solve(const vector<vector<int>>& graph, const vector<int>& entry_points, bool reverse)
{//接收一个 CFG 邻接表，根据正向或反向模式，在 CFG 外增加一个虚拟入口，然后调用 build 真正计算支配信息。
    //entry_points 入口块集合 正常一个， 但后支配分析可能有多个出口块，作为入口点。 reverse 是否反向分析，后支配分析需要反向分析。false为正向
    int node_count = graph.size();//graph CFG 的邻接表。 原 CFG 的节点数。
 // 虚拟入口编号：原图节点之外的新节点。
    int                 virtual_source = node_count;
    vector<vector<int>> working_graph;  // 真正用于计算的图：比原图多一个虚拟入口。

    if (!reverse)
    {        // 正向支配：
        // 1. 直接复制原图
        working_graph = graph;
        working_graph.push_back(vector<int>());  // 2. 在末尾添加一个虚拟入口节点
        for (int entry : entry_points) working_graph[virtual_source].push_back(entry); // 3. 虚拟入口指向所有真实入口
    }
    else
    {
                // 后支配：先构造反图。
        // 原图 u -> v，反图变成 v -> u。
        working_graph.resize(node_count + 1);
        for (int u = 0; u < node_count; ++u)
            for (int v : graph[u]) working_graph[v].push_back(u);

        working_graph.push_back(vector<int>()); // 添加虚拟入口，让它指向原来的所有出口。
        for (int exit : entry_points) working_graph[virtual_source].push_back(exit);
    }

    build(working_graph, node_count + 1, virtual_source, entry_points);
}

void DomAnalyzer::build(
    const vector<vector<int>>& working_graph, int node_count, int virtual_source, const std::vector<int>& entry_points)
{//working_graph处理后的图，已经包含虚拟入口； node_count	图节点总数，包含虚拟入口；virtual_source虚拟入口的节点编号；entry_points真实入口集合；当前实现通过虚拟入口处理入口，这里暂时不再使用
    (void)entry_points;

    // node_count 包含虚拟入口；original_n 是原来 CFG 的块数。
    const int original_n = node_count - 1;
// 清空旧结果，并重新建表。
    dom_tree.clear();//dom_tree[u]是支配树中 u 的所有孩子。
    dom_tree.resize(original_n);
    dom_frontier.clear();//dom_frontier[u] 是 u 的支配边界集合。里面的元素b，x 支配了某个能到达 b 的前驱，但 b 还有另一条路径不经过 x。所以在 b 处，x 的支配作用结束了。
    dom_frontier.resize(original_n);
    imm_dom.clear();//imm_dom[u] 是 u 的直接支配者。
    imm_dom.resize(original_n, -1);

    if (node_count <= 0) return;

    // ---------- 1. 建立反向边（前驱表），供 Cooper 迭代使用 ----------
    vector<vector<int>> backward_edges(node_count);
    for (int u = 0; u < node_count; ++u)
    {
        for (int v : working_graph[u])//working_graph 存的是后继：
        {
            if (v >= 0 && v < node_count) backward_edges[v].push_back(u);
        }
    }

    // ---------- 2. 迭代 DFS 求 RPO ----------
    vector<int>  postorder;// 后序遍历结果，入口在后； DFS 迭代实现，避免递归栈溢出。
    vector<char> seen(node_count, 0);// seen：节点是否已经入栈/访问过。
    vector<pair<int, int>> st;// st：显式模拟递归栈。
// pair 的 first 是节点编号，second 是下一条要处理的邻居下标。
// DFS 从虚拟入口开始。
    seen[virtual_source] = 1;
    st.push_back({virtual_source, 0});

    while (!st.empty())
    {
            // 取栈顶节点的状态。
    // 注意：这里不直接弹出节点，因为还要继续处理它的其它邻居。
        int u = st.back().first;
        int i = st.back().second;
        if (i < static_cast<int>(working_graph[u].size()))
        {// u 还有未处理的邻居。
            int v = working_graph[u][i];
            st.back().second++;        // 先把这个下标加一。
        // 这样下次回到 u 时，就从下一个邻居继续。
            if (v >= 0 && v < node_count && !seen[v])// v 必须合法且没访问过，才进入 v。
            {
                seen[v] = 1;
                st.push_back({v, 0});//标记压栈 把 v 压栈，相当于递归进入 dfs(v)。
            }
        }
        else
        {        // u 的所有邻居都处理完了，u 的 DFS 结束。
        // 把 u 放入后序数组。
            postorder.push_back(u);
            st.pop_back();        // 弹出 u，相当于递归返回上一层。
        }
    }//相当于dfs(virtual_source)结束，postorder 里是 DFS 后序遍历结果，入口在后。

    vector<int> rpo(postorder.rbegin(), postorder.rend());//取反
    vector<int> rpo_num(node_count, -1);
    for (size_t i = 0; i < rpo.size(); ++i) rpo_num[rpo[i]] = static_cast<int>(i);//节点 -> 它在 RPO 中的位置

    // ---------- 3. Cooper 迭代求直接支配者 ----------
    // idom[b] = b 的直接支配者。
// 初始值 -1 表示“还没算出来”。
//从虚拟入口开始，按 RPO 顺序扫描所有块；对每个块，把它所有已经算出 idom 的前驱用 intersect 求最近公共支配者；不断重复直到没有变化。rpo_num 用来在 idom 链上比较谁先往上走，最终得到包含虚拟入口的 idom 数组。
    vector<int> idom(node_count, -1);
    idom[virtual_source] = virtual_source;// 虚拟入口是整棵支配树的根，它支配自己。
// 求 a 和 b 在 idom 链上的最近公共祖先。
// 因为 idom 链是朝根走的，所以可以用 RPO 编号判断谁更靠后。
    auto intersect = [&](int a, int b) {
        while (a != b)
        {//a 和 b 的 rpo_num 比较，谁靠后谁先往上走 rpo_num 是节点在 RPO 中的位置：越靠近入口，rpo_num 越小
            while (rpo_num[a] > rpo_num[b]) a = idom[a];
            while (rpo_num[b] > rpo_num[a]) b = idom[b];
        }
        return a;
    };
// 反复迭代，直到 idom 不再变化。
    bool changed = true;
    while (changed)
    {
        changed = false;
            // 按 RPO 顺序扫描块，跳过虚拟入口。
    // 注意 i 从 1 开始，因为 RPO[0] 是虚拟入口。
        for (size_t i = 1; i < rpo.size(); ++i)
        {
            int b = rpo[i];
            if (b == virtual_source) continue;

            int new_idom = -1;
                // 对所有已经算出 idom 的前驱，求它们的最近公共支配者。
            for (int p : backward_edges[b])
            {
                if (idom[p] == -1) continue;// 这个前驱还没有 idom，暂时跳过。
                if (new_idom == -1) // 第一个可用前驱先作为候选。
                    new_idom = p;
                else
                    new_idom = intersect(p, new_idom);// 与下一个前驱的 idom 链求交。
            }
// 有候选，且和上次结果不同，就更新并继续迭代。
            if (new_idom != -1 && idom[b] != new_idom)
            {
                idom[b] = new_idom;
                changed = true;
            }
        }
    }

    // ---------- 4. 移除虚拟入口，建立真实块的 idom 与支配树 ----------
    // 真实入口的 idom 原本是虚拟入口，这里改成它自己。
    for (int u = 0; u < original_n; ++u)
    {    // 真实入口的 idom 是虚拟入口；
    // 去掉虚拟入口后，让真实入口的 idom 指向自己。
        if (idom[u] == -1 || idom[u] == virtual_source)
            imm_dom[u] = u;
        else
            imm_dom[u] = idom[u];
    }
//然后建立支配树：如果 imm_dom[u] = p 就把 u 作为 p 的孩子加入 dom_tree[p]
    for (int u = 0; u < original_n; ++u)
    {
        if (imm_dom[u] == u) continue;
        if (imm_dom[u] >= 0 && imm_dom[u] < original_n)
            dom_tree[imm_dom[u]].push_back(u);
    }

    // ---------- 5. 计算支配边界 ----------
    // 只使用原 CFG 的边，不把虚拟入口的临时边带入支配边界。
    /*x 支配了 b 的某一条前驱路径
但 b 还有另一条路径不经过 x
所以到了 b，x 的支配作用结束了*/
    for (int b = 0; b < original_n; ++b)
    {  // 只保留真实块前驱，虚拟入口不在输入里。
        vector<int> preds;
        for (int p : backward_edges[b])
        {
            if (p >= 0 && p < original_n) preds.push_back(p);
        }
        if (preds.size() < 2) continue; // 只有一个前驱时，不需要支配边界。

        for (int p : preds)
        {
            int runner = p;
            // 沿 idom 链向上走，直到碰到 b 的直接支配者。
            while (runner != imm_dom[b])
            {
                if (runner < 0 || runner >= original_n) break;
                // runner 的支配作用在 b 处结束。
                dom_frontier[runner].insert(b);

                int next = imm_dom[runner];
                if (next == runner || next < 0) break;
                runner = next;
            }
        }
    }
}/*对块 b：
    b 有多个前驱 p1, p2
    对每个前驱 p：
        找 p 的 idom 链
        直到 idom[b] 为止
        链上每个 runner 都把 b 加入自己的 DF*/

void DomAnalyzer::clear()
{
    dom_tree.clear();
    dom_frontier.clear();
    imm_dom.clear();
}
