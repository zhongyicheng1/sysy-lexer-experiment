# Lab4 代码优化 AI 使用记录

## 说明

以下内容根据 Lab4 实验期间的任务拆解、代码设计、终端输出和 Git 记录整理成对话式摘要，不是聊天软件逐字导出。

AI 在本次实验中的主要作用是：

- 解释实验要求、框架接口和优化算法；
- 比较不同优化方案的难度、依赖和答辩成本；
- 检查学生提出的实现思路是否成立；
- 阅读学生写出的代码，指出边界情况、性能问题和测试遗漏；
- 根据 IR、编译输出和测试结果帮助定位错误；
- 协助整理检查命令、验收记录和文档。

代码由小组成员实际编写和修改，AI 没有直接生成完整 Pass 实现。AI 提出的方案都经过小组成员结合框架源码、IR 输出和测试结果进行取舍；本记录中的“学生处理”部分是实际采纳和修改的内容。

---

## 对话一：3.5 分和加分项是什么关系

**学生：**

Lab4 总分是 3.5 分，基础 2.0，自由优化 1.5，为什么还有“其他优化（3 分）”？到底哪些要勾？

**AI：**

可以先拆成三个层次：

1. **基础 SSA 转换 2.0 分**  
   包括不可达删除、DCE、简单 mem2reg、完整 mem2reg。这个部分是必做基础。
2. **自由优化 1.5 分**  
   这一部分最多只计 1.5，不是把每个选项的分值都加上。选多了不会多得。
3. **其他优化 3 分**  
   这是额外加分，例如 TCO、FRE、GVN/GCM 等。

表单里“基础优化”和“其它优化”是分开的，基础 SSA 的 2.0 不在勾选选项里，由助教线下检查。

**学生处理：**

小组一开始确定 A 做不可达、DCE、ADCE、LICM，B 做简单 mem2reg 和完整 mem2reg。后来为了拿加分，A 又实现 TCO、基本块内 FRE 和标量 GVN/GCM。

---

## 对话二：先看框架有哪些接口，哪些不能直接用

**学生：**

框架里已经有 `CFG`、`DomInfo`、`Pass`，我可以直接调用它们做不可达删除和 mem2reg 吗？

**AI：**

先看实现，不要只看名字：

- `CFG::build` 会从入口 DFS，并把不可达基本块从 `Function::blocks` 中移除；
- 它不会删除可达块中 terminator 之后的残留指令；
- `DomInfo` 底层的 `DomAnalyzer` 仍然有 TODO，完整 mem2reg 依赖支配树时不能想当然；
- 框架没有现成的 use-def 链和 `replaceAllUses`；
- 修改函数结构后需要调用 `AM.invalidate(function)`。

建议先补一个统一的 use-def、操作数替换和批量删除工具，否则几个 Pass 会各自重复写一套。

**学生处理：**

新增 `middleend/pass/util/use_def.*`，实现：

- 收集每条指令使用的操作数；
- 构建 `Operand* -> 使用它的指令列表`；
- 替换函数内所有使用；
- 批量删除指令。

后面 `eliminate_unreachable`、`dce`、`adce`、`licm` 都用了这套工具。

---

## 对话三：不可达删除的检查标准

**学生：**

不可达删除是不是调用一下 CFG 就行了？终结指令后面的指令怎么处理？

**AI：**

不能只调用 CFG：

- CFG 会删不可达块；
- 但可达块里，`terminator` 后的残留指令不会自动删除。

所以 Pass 需要：

1. 触发 CFG 构建；
2. 对每个可达块保留到第一个 terminator；
3. 删除 terminator 之后的指令；
4. 失效分析缓存。

验收时看两件事：`eliUnreachablebb` 结果正确，以及生成的 `.ll` 小于 8000 字节。

**学生处理：**

实现 `EliminateUnreachablePass`：

```cpp
Analysis::AM.get<Analysis::CFG>(function);

for (auto& [blockId, block] : function.blocks)
{
    bool terminated = false;
    std::deque<Instruction*> kept;

    for (auto* inst : block->insts)
    {
        if (terminated) { delete inst; continue; }
        kept.push_back(inst);
        if (inst->isTerminator()) terminated = true;
    }

    block->insts.swap(kept);
}

Analysis::AM.invalidate(function);
```

测试结果：

```text
blockafterret.ll：1938 字节，Correct + Optimize Passed
instafterret.ll： 794 字节，Correct + Optimize Passed
```

---

## 对话四：DCE 怎样判断一个 alloca 可以删除

**学生：**

DCE 我准备遍历每个 alloca，看它有没有被 load。只有 store、没有 load 的 alloca 能不能删？

**AI：**

可以，但有几个边界：

- 只处理 `dims` 为空的标量 alloca；
- 数组/张量 alloca 不能删；
- 如果 alloca 被 GEP 使用、作为 call 实参、作为 store 的值，说明指针逃逸，要保留；
- 删除 alloca 时，要把直接以它为 ptr 的 store 一起删掉。

也就是说，不是“只看有没有 load”，而是要同时看所有 use 是否都在安全范围内。

**学生处理：**

实现 `DCEPass`：对每个标量 alloca，如果它的使用只有 load/store，且没有 load，则标记删除 alloca 和相关 store。

测试：

```text
basic_mem2reg/noloadstore.sy：
Correct Answer
Optimize Test Passed（输出中无 alloca）
```

---

## 对话五：ADCE 为什么以 store 和 call 为活跃根

**学生：**

ADCE 和普通 DCE 有什么区别？我想从最后一条指令往前删死亡代码。

**AI：**

反向标记时不能只从 `ret` 开始。至少要包括：

- `ret`；
- `br`；
- `store`；
- `call`。

原因：

- `store` 写内存，可能影响之后 load；
- `call` 可能有副作用；
- `br` 的条件影响控制流。

从这些活跃指令反向追溯定义，才能删除真正无用的纯指令。纯算术、比较、转换、GEP 和结果没人用的 load 才适合删除。

**学生处理：**

实现 `ADCEPass`，用活跃集合和 worklist 反向标记，删除没有活跃使用且没有副作用的指令。

测试：

```text
adce1：PASS
adce2：PASS
adce2 -O0：2599 行
adce2 -O1：1775 行
```

**学生补充：**

实现时也确认了当前版本的边界：它主要删除无用的纯指令和 load；对“整个死循环”的删除没有特别处理。死循环删除需要更高层的控制依赖和内存活跃性分析，属于更激进的情况。

---

## 对话六：LICM 怎样找循环、找前驱、判断不变量

**学生：**

我想实现 LICM。循环识别是不是找 CFG 里所有回边？不变量是不是只要操作数在循环外定义？

**AI：**

可以这样做，但要注意几层：

1. **回边识别**  
   有向边 `u -> v`，如果 `v` 支配 `u`，就是回边；`v` 是循环头。
2. **自然循环**  
   从回边尾开始，反向把能到达循环头的前驱加进循环集合。
3. **preheader**  
   循环外唯一前驱，并且该前驱只跳转到循环头。没有这样的前驱时，保守跳过。
4. **不变量判断**  
   指令是纯指令，且所有操作数在循环外定义或已经是外提后的值。
5. **load 的安全性**  
   只能处理直接来自标量 alloca/global 的 load，且循环内没有 store 到同一地址；有 call 时保守跳过 load。
6. **除法**  
   如果除法在条件分支内部，可能受守卫，不能随便外提；可以先保守处理。

**学生处理：**

实现 `LICMPass`：

- 用 CFG 的 DFS 树找回边；
- 构造自然循环；
- 找 preheader；
- 只外提纯指令和安全的标量 load；
- 对嵌套条件中的除法做了保守判断。

测试：

```text
licm1：PASS
licm1 循环体指令数：约 50 → 6
```

尤其注意 `licm1` 中受 `evil_p != 0` 保护的那条 `a / evil_p` 不能被提前执行；实际 IR 中它仍留在条件分支里。

---

## 对话七：TCO 为什么第一版没有生效

**学生：**

TCO 的思路是找自递归调用，然后把调用改成更新形参并跳到循环头。但是第一次实现后，`fact` 函数里仍然有 `call @fact`，为什么？

**AI：**

先看流水线顺序。`UnifyReturnPass` 如果先把多个 `ret` 合并成出口块和 phi，原来的：

```llvm
%r = call i32 @fact(...)
ret i32 %r
```

就会变成：

```llvm
%r = call i32 @fact(...)
br label %exit
...
exit:
%v = phi ...
ret %v
```

这样就不再满足“call 后紧跟 ret”的形状，TCO 自然找不到尾调用。

因此 TCO 必须放在 `UnifyReturn` 之前。

**学生处理：**

调整流水线：

```text
TCO
→ UnifyReturn
→ EliminateUnreachable
→ DCE
...
```

重新测试：

```text
fact(5, 1)：
-O0：120
-O1：120
```

并在 `-O1` 的 `fact` 中确认自递归 `call` 已经消失。

**学生补充：**

实现时还处理了这些边界：

- 只认自递归调用；
- call 后面必须紧跟 ret；
- 调用结果只能被这个 ret 使用；
- 参数必须能映射到入口块的形参 alloca；
- 入口块不能被其他块跳入，也不能出现在 phi incoming 中；
- 入口块保留 alloca 和形参初始化，函数主体移动到新循环头；
- 多个尾调用都改成写回参数 alloca 再跳回循环头。

---

## 对话八：FRE BasicBlock 的表达式表和内存表

**学生：**

我想在基本块内做完整冗余消除：算术表达式用表达式表缓存，load 用地址表缓存。这样够吗？

**AI：**

表达式表本身容易，但内存部分要处理边界：

1. 同一个指针重复 load 可以复用；
2. store 之后同一指针的 load 可以直接使用 store 的值；
3. 相同地址、相同值的重复 store 可以删除；
4. store 可能和其他 load 别名，要失效对应的 load；
5. call 可能读写任意内存，保守清空 load 表；
6. 不同 alloca/global 可以判定不别名，GEP 要尽量追溯到根 alloca；
7. 表达式 key 要包含操作码、类型、比较条件，并考虑交换律。

尤其是 call：不能因为 call 没有直接使用某个标量 alloca，就认为它不会改内存；但可以保守地清空内存表，纯表达式表仍可保留。

**学生处理：**

实现 `FREBasicBlockPass`：

- 基本块内表达式表；
- load 表；
- store-to-load 转发；
- store 时按指针根判断别名；
- call 时清空 load 表；
- 重复 store 删除。

测试：

```text
fre1（两个分支/语句重复计算 a+1）：
-O0：24
-O1：24

fre2（store 后重复 load）：
-O0：6
-O1：6，IR 中 load 被 3 替换
```

另外，`basic_mem2reg/samebb` 也通过了 no-alloca 检查。

---

## 对话九：为什么最终选择这三个加分项

**学生：**

第 4 节加分项很多，选哪些既能超过 3 分，又相对好答辩？

**AI：**

不建议选算法复杂的 SSAPRE、循环展开、循环融合等。可以从已有基础出发：

- 已有 LICM 和循环识别，可以考虑内存+call 的扩展；
- TCO 相对独立；
- FRE BasicBlock 概念清晰；
- GVN/GCM 的标量版本不涉及内存别名，比内存 FRE 好讲。

如果要以较小的实现和复习成本超过 3 分，推荐：

```text
TCO 0.7
FRE in BasicBlock（Memory+Call）1.0
GCM/GVN（标量）1.5
合计 3.2
```

这样只选三项，答辩重点明确，也刚好超过 3 分上限。

**学生处理：**

最终确定冲刺这三项，并在全部实现并验收后准备填写表单。

---

## 对话十：GVN/GCM 为什么需要自己算支配树

**学生：**

GVN 要对表达式做全局值编号。框架有 `DomInfo`，是不是直接用它？

**AI：**

框架的 `DomAnalyzer` 仍有 TODO。如果直接依赖它，可能需要先补 LT 算法。对当前目标来说，可以在 Pass 内单独计算一个轻量支配树：

1. 用 CFG 做迭代 DFS 求逆后序 RPO；
2. 用 Cooper 迭代法求 `idom`；
3. 建支配树孩子表；
4. 用 `idom` 链实现 `dominates` 和 `lca`。

GVN 再按支配树先序遍历，用一个带作用域的表达式表：

- 进入块时继承父块表达式；
- 当前块新增表达式加入表；
- 离开块时撤销本块新增项；
- 相同表达式在支配范围内复用。

这样比集合迭代法更适合大函数。

**学生处理：**

在 `GVNGCMpass` 中实现 RPO、`idom`、支配树和带作用域表达式表。

---

## 对话十一：第一版 GCM 为什么只提升了加法，没有合并 `mul`

**学生：**

第一版 GCM 运行时，两个分支里的 `add 3,0`、`add 4,0` 已经提到 Block0 了，但两个分支里的 `mul 3,4` 还各有一份。分组明明应该一样，为什么没有合并？

**AI：**

因为分组时用的是提升前的操作数：

- 两个分支的 `mul` 原本分别使用各自分支里的 `add 3,0` 和 `add 4,0` 的结果；
- 先提升字面量加法后，两个 `mul` 的操作数才变成相同的寄存器；
- 但本轮 `groups` 已经建立，不会重新分析依赖它的表达式。

所以 GCM 要做多轮迭代：每一轮重新构建指令位置和表达式 key，第一轮提升操作数，第二轮再合并依赖它们的 `mul`。

另外，提升到 LCA 时要把指令插在：

- 所有 phi 之后；
- 所有 LCA 内操作数定义之后；
- 并且要求其他操作数的定义支配 LCA。

除法/取余不做跨分支推测提升，避免改变除零行为。

**学生处理：**

把 GCM 改为最多三轮迭代，每轮重建 `blockOf`、`defBlock`、`defInst` 和分组；提升后重新计算 LCA 和候选。

验证程序：

```c
int main() {
    int x = getint();
    int y;
    if (x > 0)
        y = 3 * 4 + x;
    else
        y = 3 * 4 + 100;
    putint(y);
    putch(10);
    return 0;
}
```

结果：

```text
-O0：x=5 -> 17，x=-1 -> 112，mul 条数=2
-O1：x=5 -> 17，x=-1 -> 112，mul 条数=1
```

`-O1` 中唯一的 `mul` 位于 Block0，说明重复计算被提升并合并。

---

## 对话十二：合并 B 的 mem2reg 时为什么不能直接 merge

**学生：**

`lab4-baseline` 有 B 的 mem2reg，`lab4-opt` 有 A 的部分和三项加分，能不能直接 `git merge`？

**AI：**

先检查两个分支的共同历史。如果 `git merge-base` 为空，说明它们是两条独立历史，直接 merge 会带入大量无关的基线文件，并且同名 Pass 很可能冲突。

更稳妥的方式是：

- 以 `lab4-opt` 作为最终集成分支；
- 只从 `lab4-baseline` 迁移 `mem2reg.*` 和它依赖的 `util.*`；
- 保留 `lab4-opt` 的 Lab3 张量代码；
- 修改 `main.cpp` 的流水线顺序；
- 重新做 clean build 和全量测试。

最终顺序：

```text
TCO
→ UnifyReturn
→ EliminateUnreachable
→ DCE
→ Mem2Reg
→ FRE BasicBlock
→ GVN/GCM
→ ADCE
→ LICM
```

**学生处理：**

按这个方案手工迁移 `mem2reg` 和 `util`，并确认没有覆盖张量相关代码。

---

## 对话十三：合并后 Basic 为什么只剩 97/100

**学生：**

合并后 `optimize_test` 和大部分用例都过了，但 Basic 变成 97/100。失败的三个是：

```text
92_cycle_find.sy
94_linked_list.sy
100_long_line.sy
```

输出都是 `Compile Time Limit Exceed`。单独测 `92_cycle_find.sy` 需要 56 秒，这是哪个 Pass 慢？

**AI：**

这三个都是较大的 CFG。先检查 mem2reg 的支配树实现。如果它使用集合迭代：

```text
dom[b] = {b} ∪ ⋂ dom[pred]
```

每一步都复制、求交 `unordered_set`，在大函数上会非常慢。可以改成：

- 迭代 DFS 求 RPO；
- Cooper 迭代法求 `idom`；
- 用 `idom` 链计算支配边界。

这样复杂度会明显下降，而且不改变对外接口。

**学生处理：**

把 `mem2reg.cpp` 中的 `computeDominatorInfo` 替换成 RPO + Cooper 实现。修改后：

```text
92_cycle_find.sy：0.15 秒
Basic O1：100 / 100
Advanced O1：100 / 100
Basic O2：100 / 100
Advanced O2：100 / 100
```

---

## 对话十四：需要检查哪些验证项

**学生：**

合并后功能看起来正常了，还要检查什么才能算完成？

**AI：**

至少要有以下几类：

1. **clean build**  
   `make clean && make -j2`，不能依赖之前的对象文件。
2. **官方优化测试**  
   `python3 optimize_test.py`；特别看 `samebb`、`eliUnreachablebb` 和 `complex_phi`。
3. **普通功能回归**  
   Basic/Advanced 的 `-O1`、`-O2` 都要跑。
4. **自定义优化检查**  
   - TCO：递归结果是否一致，IR 中是否还有自递归；
   - FRE：重复 load/store 是否减少，结果是否一致；
   - GVN/GCM：重复 `mul` 数量是否从 2 变 1，输出是否一致；
   - ADCE/LICM：官方用例和自定义用例。
5. **IR 结构检查**  
   - mem2reg 后 alloca 是否为 0；
   - 是否出现 phi；
   - `.ll` 是否能被 `llvm-as` 接受。
6. **张量回归**  
   老师张量综合用例在 `-O1` 下仍要匹配。

**学生处理及结果：**

```text
clean build：              通过
optimize_test.py：         全部通过
Basic O1：                 100 / 100
Advanced O1：              100 / 100
Basic O2：                 100 / 100
Advanced O2：              100 / 100
ADCE adce1/adce2：          PASS
LICM licm1：                PASS
TCO：                      120 / 120
FRE：                      24 / 24
GVN/GCM：                  17 / 112，mul 2 → 1
complex_phi：              alloca=0，phi=23
张量 -O1：                 TENSOR_O1_MATCH
```

---

## 对话十五：GitHub 推送时为什么卡住

**学生：**

代码已经提交到本地，但 `git push` 一直卡住或失败，报无法连接 127.0.0.1:8899。

**AI：**

先分开检查三件事：

1. `Resolve-DnsName github.com` 解析到什么 IP；
2. Git 的全局 `http.proxy` / `https.proxy` 是否配置了不可用的代理；
3. 真正的 GitHub IP 和 443 端口能否连接。

如果 DNS 被解析到错误地址、代理又失效，可以临时：

```text
-c http.proxy=
-c https.proxy=
-c http.curloptResolve=github.com:443:<可用 IP>
```

绕过代理并指定 IP，不要直接修改全局配置。

**学生处理：**

检查发现：

```text
github.com 被解析为 20.6.7.17，连接失败
全局代理 127.0.0.1:8899 没有监听
140.82.112.3:443 可以连接
```

使用临时参数成功推送：

```text
4a0cdec..b808373  lab4-opt -> lab4-opt
```

远程校验：

```text
b808373b756ddec6b5233ab7d1b4265b37813797  refs/heads/lab4-opt
```

---

## 对话十六：答辩表单如何勾选

**学生：**

现在 `lab4-opt` 包含基础、ADCE/LICM 和三项加分，表单应该怎么填？

**AI：**

只勾真实完成并能讲清楚的内容：

```text
第 3 节：
[✓] 2. 标量运算的循环不变量外提 1.5

第 4 节：
[✓] 尾递归转循环 TCO 0.7
[✓] FRE in BasicBlock（Memory+Call）1.0
[✓] 部分冗余消除 GCM/GVN（标量）1.5
```

三项合计 3.2，超过 3 分上限，计 3 分。

不勾未实现的 SCCP、CSE、函数内联等。ADCE 虽然实现了，但第 3 节 LICM 单项已经是 1.5；如果助教允许，也可勾 LICM + ADCE，但最终仍只计 1.5。

答辩准备重点：

- 每项优化的输入 IR 和输出 IR；
- 为什么放在流水线的这个位置；
- 如何保证不改变程序语义；
- 遇到过的 bug 和修正；
- 如何用 `-O0` / `-O1` 对比和官方测试验证。

---

## 对话十七：把 mem2reg 和 GVN/GCM 的支配树统一到 DomInfo

**学生：**

现在 mem2reg 里有一套 `DominatorInfo`，GVN/GCM 里又有一套 RPO/idom/dominates/lca，而框架的 `DomInfo` 还没有真正用起来。这样代码重复，答辩时也不好解释。是不是应该把 `DomAnalyzer` 的 TODO 补完，然后两个 Pass 都使用 `DomInfo`？

**AI：**

从架构上看应该这样做。`DomInfo` 已经是框架提供的公共分析接口，理论上只需要实现一次 `DomAnalyzer`，然后：

```text
mem2reg       -> AM.get<DomInfo> -> 使用 idom/dom_tree/dom_frontier
GVN/GCM       -> AM.get<DomInfo> -> 使用 idom/dom_tree 计算 LCA
```

这样比两个 Pass 各自计算一份支配树更清晰，也避免以后两套实现的判定不一致。实现前先做备份，再把改动限制在分析和两个 Pass 内，最后重新跑全量测试。

**学生处理：**

先创建备份分支：

```text
backup/lab4-opt-before-dom-unify
```

然后在 `utils/dom_analyser.cpp` 中实现 `DomAnalyzer::build`：

- 先求 CFG 的 RPO；
- 用 Cooper 迭代法求直接支配者 `idom`；
- 构建支配树 `dom_tree`；
- 根据 idom 链计算支配边界 `dom_frontier`；
- `solve` 中为了兼容多入口构造的虚拟源，在输出前移除，并把真实入口的 `idom` 指向自己。

之后修改两个 Pass：

```text
mem2reg.cpp:
  删除 DominatorInfo 和 computeDominatorInfo
  改用 AM.get<Analysis::DomInfo>
  phi 插入使用 getDomFrontier()
  重命名使用 getDomTree()
  alloca 初始化判断使用 getImmDom()

gvn_gcm.cpp:
  删除局部 RPO/idom 计算
  改用 DomInfo 的 getImmDom()/getDomTree()
  用支配树深度计算 LCA
```

改完后重新 clean build，并再次运行：

```text
optimize_test.py：         全部通过
Basic / Advanced O1/O2：   100 / 100
ADCE / LICM：              PASS
TCO / FRE / GVN-GCM：      输出一致，GVN mul 2 → 1
complex_phi：              alloca=0，phi=23
张量 -O1：                 TENSOR_O1_MATCH
```

同时给这次新增和修改的 Pass 补充了函数级、代码块级注释，保留了之前手工添加的 CFG/use-def 注释。

---

## 工作与 AI 辅助范围

**成员 A：**

- 实现不可达删除、DCE、ADCE、LICM；
- 实现 TCO、FRE BasicBlock、标量 GVN/GCM；
- 实现 DomAnalyzer，并让 mem2reg 与 GVN/GCM 统一使用 DomInfo；
- 接入 `-O1` 流水线；
- 完成与 B 的 mem2reg 合并、性能修复和回归；
- 整理各优化的检查方法、测试结果和文档。

**成员 B：**

- 实现简单 mem2reg 和完整 mem2reg；
- 计算支配树、支配边界、phi 插入和变量重命名；
- 提供 `lab4-baseline` 分支和基础优化验收记录。

**AI：**

- 解释实验要求、框架接口和优化概念；
- 对方案选择、流水线顺序和算法边界提出建议；
- 审查学生写出的代码，指出别名、SSA、支配关系、性能和测试问题；
- 根据终端输出、IR 和测试结果协助定位错误；
- 协助整理本记录。

所有代码和测试结论均经过小组成员实际修改、构建、运行和验收；本记录用于说明 AI 在思路讨论、代码审查和调试中的辅助范围，不代替小组成员对实现的理解和维护。
