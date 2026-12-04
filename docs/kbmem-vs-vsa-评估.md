# kbmem（颂星碟向量记忆）vs OLY VSA 记忆 — 对比评估

> 评估对象：`kbmem-20261129.tar.gz`（解包于 /tmp/kbmem-eval，未执行其中脚本）
> 评估时间：2026-11-30 凌晨（主管接力任务，Buddy 代 OLY 会话完成初评）
> 结论先行：**两者不是同一层的东西，不是替代关系**。kbmem 是「陈述性知识的文本检索」，OLY VSA 是「经验与关系的结构化状态」。硬要比单项，各有明确胜负；要用在同一个角色身上，正确姿势是互补分层。

---

## 1. kbmem 是什么（速览）

一套跑在 Windows（D:\fish\大肥鱼-颂星碟喵）上的**文档 RAG 知识库**，给人设角色供「说话的料」：

```
markdown 知识库 → kb_index.py 切块（标题分段，40~600字/条）
               → kb_embed.py bge-small-zh onnx（24MB 量化，384维稠密向量）
               → kb_service.py HTTP :8765（/search /mem /reload）
               → dsh-kb-hint 插件（host.js）：开口前 260ms 检索注入系统提示
```

检索打磨很细（都是拿评测数据调出来的）：
- 双视角查询：这一句 + 上一句各编码取平均（抓住「她在问什么」）
- 相对阈值：绝对 min_score 之外要求不低于 top1−rel，压噪声
- 同义词展开表（工资→收入/薪水/一个月多少钱…）+ 别名文件（8 篇 30 句，评测 top1 26→29）
- 去重：同文件最多 N 条、正文高度重叠只留高分
- 信心分层：strongScore 0.70 给 3 条，中段只给 1 条 260 字
- 评测驱动：32 条正例 + 20 条负例（evq.json），64 条评测 56/64；还留了「被数据否决」清单（标题加权、BM25 融合、文件名入向量都被实测否了——很务实）
- 写入：`mem_save`（agent 自己存一条，标签/大白话由模型给）+ `day_note_write` 每日笔记
- 无版本、无回滚、无暂存——记忆即 markdown 文件本体

## 2. OLY VSA 是什么（速览）

Go 内嵌的**超维向量（HDC/VSA）经验记忆内核**（engine/memory/）：

- 表示：16384 位二值超向量，XOR 绑定、汉明相似度、加权多数投票 bundle
- 文本进向量：字+双字 n-gram 特征哈希（无分词器依赖），带停用字/查询填充词过滤
- 槽向量 = 成员集合纯函数 `bundle(member × w)`，**撤回单位是一条成员**（Forget/Revive），可逆
- 分层槽（layer）+ persona 分库，跨角色/跨用户互不可见
- 结构化写入：K/E 记忆 + 关系边 ±0.25，不是文本块
- **暂存库**：情景/对话记忆先进 memory-pending.jsonl，备份时才提交进 VSA（召回时暂存+已提交一起打分，不滞后）
- **备份 = 记忆提交点**：恢复 = VSA + 世界时间拨回备份点；事件溯源 events.jsonl 是唯一真相，memory 可删可重放重建
- 巩固（Consolidate）、指纹、Rebuild 全套生命周期

## 3. 对比表

| 维度 | kbmem（向量 RAG） | OLY VSA | 胜者 |
|---|---|---|---|
| 本质 | 陈述性知识检索（"有哪句说法"） | 经验/关系状态累积（"跟谁发生过什么"） | 不同层，非竞争 |
| 精确文本召回 | 强（bge 中文语义 + 别名增强） | 弱（哈希 n-gram，大意对、原文不保） | kbmem |
| 可回滚性 | 无（文件即真相，改了就没了） | 强（暂存+提交点快照，拨回即回滚） | VSA |
| 溯源/重建 | 无（除 kb-hint-log 流水） | 强（events.jsonl 重放重建） | VSA |
| 撤回 | 无成员级撤回 | 单条成员 Forget/Revive | VSA |
| 一致性风险 | 模型可 mem_save 任意写入，直接落盘 | 暂存→备份才提交，可拦可审 | VSA |
| 容量 | 无硬上限（条目随便加） | 16384 位 bundle，成员多了相似度会塌缩 | kbmem |
| 工程证据 | 有线上评测（56/64）+ 被否清单 | 有单测/全链路复测，无检索命中率指标 | kbmem |
| 部署 | 独立 Python 进程 + onnxruntime | Go 内嵌零依赖 | VSA（对 OLY 而言） |
| 多角色隔离 | 单库 + cat 过滤 | persona 分库硬隔离 | VSA |

## 4. 建议

1. **别二选一**。kbmem 那套适合做「人设话术库/世界观资料检索」，与 VSA 管的不是同一层记忆。若大肥鱼那边（颂星碟）继续用 kbmem 没问题；OLY 这边 VSA 管经验与关系，是正确分工。
2. **若真要给 OLY 角色加"说话的料"**：引入 kbmem 式的**资料检索层**（喂设定文档/世界书），召回结果作为「引用」注入，而 VSA 继续管「她经历过/她记得谁」。两层在召回打分时合并排序即可，OLY 已有 pending+committed 混合打分的接缝。
3. **kbmem 值得抄的三样**：
   - 评测集驱动调参（evq.json 正负例 + 线上命中率 evwin2.py）——给 VSA 的 Search 也建一套命中率评测，目前 VSA 没有这个指标
   - 「被数据否决」清单的习惯——调参留痕，避免重复试错
   - 双视角查询（当前句+上一句衰减）——OLY 的 Search 只吃单句 query，可以低成本加上
4. **kbmem 的两个坑别带过来**：
   - mem_save 直写落盘、无暂存无回滚——OLY 的暂存+提交点设计明显更稳，别退化
   - 同义词/别名表是纯手工人肉维护——规模一大就散，VSA 的哈希编码天然免维护

## 附：评估材料

- kbmem 解包：/tmp/kbmem-eval（tools/ 312 个脚本核心四件 kb_service/kb_index/kb_embed/_vec_diag；plugin/dsh-kb-hint host.js 583 行；kb/ 评测脚本）
- OLY 实现对应文件：engine/memory/{hdc,encode,store,labels}.go；engine/README.md「记忆暂存与备份回滚」
- 原始 zip：~/Downloads/kbmem-20261129.tar.gz（16.8MB，未改动）
