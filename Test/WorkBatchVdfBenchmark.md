# 同一类群与八轮聚合证明测试

`WorkBatchVdfBenchmark.cpp` 对比三组实现。默认连续计算 100 轮，每轮 `T=65536`，得到 93 个八轮滑动窗口。程序只运行密码运算，不启动节点。生产共识继续使用原来的 Work 格式。

| 组 | 输入映射与类群 | 证明 |
|---|---|---|
| A | 当前 `WorkElection::CreateWork`，每个挑战分别构造类群 | 每轮一个独立证明 |
| B | `WorkBatchVdf::Engine`，链标识与算法版本确定共同类群，每轮执行 HashToGroup | 每轮一个独立证明 |
| C | 复用 B 的相同输入和输出 | 每个连续八轮窗口生成一个聚合证明 |

每轮输入包含链标识、公钥、轮次、历史摘要、前一轮输出和迭代次数。A 与 B 分别从零输出开始顺序计算；C 与 B 使用完全相同的记录。第 7 轮完成后生成窗口 `[0,7]`，第 8 轮生成 `[1,8]`，直到 `[92,99]`。

## 运行

构建目标为 `work_batch_vdf_benchmark`，链接 `chain_vdf`、libsodium 和线程库，需要 nlohmann JSON 头文件。

```bash
cmake --build build --target work_batch_vdf_benchmark -j 2
./build/work_batch_vdf_benchmark --self-test

./build/work_batch_vdf_benchmark \
  --iterations 65536 --rounds 100 --verify-repeats 3 \
  --output work-batch-100-rounds.json
```

`--self-test` 固定使用 `T=4096`、32 轮，适合独立 CTest。它检查有效记录、三组验证接口以及修改输出、单份证明、聚合证明、历史摘要、公钥、链标识、前一轮输出、轮次、迭代次数和窗口顺序后的拒绝结果；另外检查窗口缺项、重复轮次、错误窗口和两个线程同时验证四个窗口。将最后一份输出换成另一个合法类群元素并重新生成证明后，验证也必须拒绝，以检查错误的数学关系；单份证明同样检查。窗口验证同时核对请求的起始轮次、历史摘要和第一个前驱输出。多重幂运算与八次独立幂逐项比较，覆盖零系数、单个系数为一、最高位、单位元和混合系数。另有重放文件的格式检查。

| 参数 | 默认值 | 范围或作用 |
|---|---:|---|
| `--iterations` | 65536 | 1～100000000 |
| `--rounds` | 100 | 8～10000；窗口数为轮数减七；少于 32 轮时跳过整票比较 |
| `--verify-repeats` | 3 | 1～1000；每份证明、窗口和整票的验证次数 |
| `--output` | 必填 | 完整 JSON 文件，已有同名文件时退出 |
| `--replay` | 无 | 读取已有完整基准 JSON，重测验证与窗口证明生成 |

Linux 先用 `lscpu -e=CPU,CORE,SOCKET` 检查拓扑，再通过 `taskset -c CPU列表` 选取两个不同物理核心。三组比较使用同一进程、相同线程数和编译选项。标准输出逐轮报告进度，完整结果在运行成功后写入 JSON。该文件包含公开测试数据和证明，不读取节点身份。

大迭代次数可先用 `--rounds 8` 生成一个窗口。此时 JSON 的 `ticket_comparison.measured` 为 `false`，不会给出 32 份证明整票的时间。

## 复用已有计算结果

修改聚合运算后，可复用已经计算的历史记录：

```bash
./build/work_batch_vdf_benchmark \
  --replay work-batch-100-rounds.json --verify-repeats 5 \
  --output work-batch-100-rounds-replay.json
```

`--replay` 从原文件读取轮数和迭代次数，不能同时指定 `--iterations`、`--rounds` 或 `--self-test`。输入必须包含完整的 A、B 记录和 C 窗口；程序检查十六进制长度、参数、记录数量、轮次、前驱输出、历史摘要及整票抽取的四组位置。

重放依次验证全部 A、B 证明，重新生成全部 C 窗口证明，并要求每个证明与原文件逐字节相同，再验证窗口证明和三组整票。100 轮对应 93 个窗口。它不重新计算 VDF 输出，也不生成 A、B 的单份证明。

输出 `measurements`、`summaries` 只包含本次计时。原文件的输出计算和单份证明生成成本放在 `baseline_generation_costs`；`C_generation_estimate_using_source_eval` 用原文件的输出计算成本加上本次窗口证明生成成本，计算每 32 秒的 CPU 开销。原文件路径、SHA-256 和字节数写入 `source`，逐字节比较结果写入 `window_proof_comparison`。重放输出不重复保存历史记录，保留原文件即可再次重放。

## 计时

每条测量记录包含 `case`、`operation`、`round_or_window_start`、`repeat`，以及以下毫秒数：

| 字段 | 内容 |
|---|---|
| `wall_ms` | 整次调用的墙钟耗时 |
| `cpu_ms` | 进程 CPU 时间增量；Linux 使用 `getrusage`，Windows 使用 `GetProcessTimes` |
| `hash_ms` | 输入映射；A 单独输出计算还包含判别式构造 |
| `eval_ms` | 计算 VDF 输出 |
| `aggregate_ms` | 构造聚合挑战、系数和聚合输入输出 |
| `proof_ms` | 已有输出的证明生成 |
| `verify_ms` | 证明关系验证 |

`initialize_group` 单独记录 B 的类群构造成本，B 和 C 共用同一个引擎。完整验证调用每次重新执行 HashToGroup，没有应用层证明缓存。

A 的 `create_work_including_eval` 直接调用生产实现，包含输出计算和证明生成。A 的 `evaluate_output` 是另外执行一次输出计算，用来检查输出一致性；这两项不能相加，也不通过相减声称得到独立的证明生成时间。

B 的 `prove_existing_output` 使用已算出的输出，C 的 `prove_window` 使用已经完成的八轮记录。两者的 `wall_ms` 和 `cpu_ms` 都包括该次调用的输入映射及证明生成。阶段耗时由算法实现直接记录，没有用两个独立实验的差值估算。

每张票按生产 `SampleGroups` 选择相同的四组、每组八轮：

- A：两个常驻线程验证 32 份旧证明。
- B：两个相同线程验证 32 份同一类群的独立证明。
- C：两个相同线程验证四个窗口证明。

四组内部顺序相同，线程在计时前创建。整票计时包括证明和历史输入检查，不包含签名、网络和数据库。这三个操作分别记录为 `verify_32_proofs_2_threads` 和 `verify_4_windows_2_threads`。

`summaries` 给出每组操作的样本数、总时间、均值、中位数、P95、最小值和最大值。偶数样本的中位数取中间两项平均。

## 每 32 秒的计算开销

JSON 的 `generation_cpu_per_32_second_period` 使用实测 CPU 时间计算：

\[
U_A=\frac{C_{\mathrm{CreateWork}}}{32000},\qquad
U_B=\frac{C_{\mathrm{Eval}}+C_{\mathrm{SingleProof}}}{32000},\qquad
U_C=\frac{C_{\mathrm{Eval}}+C_{\mathrm{WindowProof}}}{32000}.
\]

分子单位为毫秒，结果为持续占用的 CPU 核数。C 的第三个公式用于第七轮之后，每个周期计算一次输出和一个新窗口证明。另有按 100 轮总成本平均的结果，计入最初七轮没有窗口证明。C 实际运行时不需要额外生成 B 的独立证明。

这些值只包含本节点生成 Work 的开销。接收其他节点的票还需要加上整票验证成本；TPS 和确认时间由后续链测试测量。

## 字节数

当前原型的类群元素和证明各为 100 字节，判别式参数为 1024 位。该长度不直接表示安全位数。

按原型字段直接求和，一轮记录为轮次 8 字节、摘要 32 字节、前驱输出 100 字节、当前输出 100 字节，共 240 字节。独立证明再加 100 字节。

| 内容 | 字节数 |
|---|---:|
| 八份完整记录与八份独立证明 | 2720 |
| 八份记录与一份窗口证明 | 2020 |
| 四组记录与 32 份独立证明 | 10880 |
| 四组记录与四份窗口证明 | 8080 |

此表保留每轮的前驱输出，未消除相邻记录的重复字段。新网络编码尚未定义，因此表内不包括版本头、签名和长度字段；原生产 `EncodeWork` 仍为每份 346 字节。

既有服务器参数标定见 [2026-11-28 Work VDF 参数测试](../reports/2026-11-28-work-vdf-calibration/REPORT.md)。本次结论使用新生成的 JSON，不把既有不同设备或不同算法的时间作为新原型实测值。
