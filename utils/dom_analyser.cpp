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

using namespace std;

DomAnalyzer::DomAnalyzer() {}

void DomAnalyzer::solve(const vector<vector<int>>& graph, const vector<int>& entry_points, bool reverse)
{
    int node_count = graph.size();

    int                 virtual_source = node_count;
    vector<vector<int>> working_graph;

    if (!reverse)
    {
        working_graph = graph;
        working_graph.push_back(vector<int>());
        for (int entry : entry_points) working_graph[virtual_source].push_back(entry);
    }
    else
    {
        working_graph.resize(node_count + 1);
        for (int u = 0; u < node_count; ++u)
            for (int v : graph[u]) working_graph[v].push_back(u);

        working_graph.push_back(vector<int>());
        for (int exit : entry_points) working_graph[virtual_source].push_back(exit);
    }

    build(working_graph, node_count + 1, virtual_source, entry_points);
}

void DomAnalyzer::build(
    const vector<vector<int>>& working_graph, int node_count, int virtual_source, const std::vector<int>& entry_points)
{
    (void)entry_points;

    // node_count 包含虚拟入口；original_n 是原来 CFG 的块数。
    const int original_n = node_count - 1;

    dom_tree.clear();
    dom_tree.resize(original_n);
    dom_frontier.clear();
    dom_frontier.resize(original_n);
    imm_dom.clear();
    imm_dom.resize(original_n, -1);

    if (node_count <= 0) return;

    // ---------- 1. 建立反向边（前驱表），供 Cooper 迭代使用 ----------
    vector<vector<int>> backward_edges(node_count);
    for (int u = 0; u < node_count; ++u)
    {
        for (int v : working_graph[u])
        {
            if (v >= 0 && v < node_count) backward_edges[v].push_back(u);
        }
    }

    // ---------- 2. 迭代 DFS 求 RPO ----------
    vector<int>  postorder;
    vector<char> seen(node_count, 0);
    vector<pair<int, int>> st;
    seen[virtual_source] = 1;
    st.push_back({virtual_source, 0});

    while (!st.empty())
    {
        int u = st.back().first;
        int i = st.back().second;
        if (i < static_cast<int>(working_graph[u].size()))
        {
            int v = working_graph[u][i];
            st.back().second++;
            if (v >= 0 && v < node_count && !seen[v])
            {
                seen[v] = 1;
                st.push_back({v, 0});
            }
        }
        else
        {
            postorder.push_back(u);
            st.pop_back();
        }
    }

    vector<int> rpo(postorder.rbegin(), postorder.rend());
    vector<int> rpo_num(node_count, -1);
    for (size_t i = 0; i < rpo.size(); ++i) rpo_num[rpo[i]] = static_cast<int>(i);

    // ---------- 3. Cooper 迭代求直接支配者 ----------
    vector<int> idom(node_count, -1);
    idom[virtual_source] = virtual_source;

    auto intersect = [&](int a, int b) {
        while (a != b)
        {
            while (rpo_num[a] > rpo_num[b]) a = idom[a];
            while (rpo_num[b] > rpo_num[a]) b = idom[b];
        }
        return a;
    };

    bool changed = true;
    while (changed)
    {
        changed = false;
        for (size_t i = 1; i < rpo.size(); ++i)
        {
            int b = rpo[i];
            if (b == virtual_source) continue;

            int new_idom = -1;
            for (int p : backward_edges[b])
            {
                if (idom[p] == -1) continue;
                if (new_idom == -1)
                    new_idom = p;
                else
                    new_idom = intersect(p, new_idom);
            }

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
    {
        if (idom[u] == -1 || idom[u] == virtual_source)
            imm_dom[u] = u;
        else
            imm_dom[u] = idom[u];
    }

    for (int u = 0; u < original_n; ++u)
    {
        if (imm_dom[u] == u) continue;
        if (imm_dom[u] >= 0 && imm_dom[u] < original_n)
            dom_tree[imm_dom[u]].push_back(u);
    }

    // ---------- 5. 计算支配边界 ----------
    // 只使用原 CFG 的边，不把虚拟入口的临时边带入支配边界。
    for (int b = 0; b < original_n; ++b)
    {
        vector<int> preds;
        for (int p : backward_edges[b])
        {
            if (p >= 0 && p < original_n) preds.push_back(p);
        }
        if (preds.size() < 2) continue;

        for (int p : preds)
        {
            int runner = p;
            while (runner != imm_dom[b])
            {
                if (runner < 0 || runner >= original_n) break;
                dom_frontier[runner].insert(b);

                int next = imm_dom[runner];
                if (next == runner || next < 0) break;
                runner = next;
            }
        }
    }
}

void DomAnalyzer::clear()
{
    dom_tree.clear();
    dom_frontier.clear();
    imm_dom.clear();
}
