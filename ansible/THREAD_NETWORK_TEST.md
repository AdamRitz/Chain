# 线程和连接数对比

全部组合固定 `committee-tx-relay=0`。发送器只向普通节点发交易，随委员会变化调整入口。委员会继续验证交易、出块、发送区块及回复按哈希请求的交易。

| 方案 | 交易及区块内交易验签 | Work 证明验证 |
| --- | --- | --- |
| A | 共用 2 个线程 | 与交易共用 |
| B | 2 个线程 | 独立 1 个线程 |
| C | 2 个线程 | 独立 2 个线程 |

三种方案均用独立一个线程处理原生交易验签后的登记、回执、拼包和转发。计算线程提交处理结果后继续下一批。每个转发任务最多处理 256 笔已有结果，不等待凑满。接收时的数量和字节预留保留到处理结束，队列仍受原有容量限制。EVM 交易保持原有路径。

`--work-verify-threads 0/1/2` 选择 A/B/C。`--tx-postprocess-threads 1` 开启独立处理，设为 0 可复现原先在计算线程完成登记转发的方式。YAML 使用 `work_verify_threads`、`tx_postprocess_threads`。区块引用正在验证的票时，提升对应 Work 队列中剩余证明组的优先级，复用结果。

Work 生成仍用独立一个线程，当班出块及 Work 数学验证期间暂停，之后继续。T=3,000,000、4组×16周期、200ms、6000笔、五人各连续32块等参数保持一致。复用的百节点历史创世中，接管超时为2个时间片；准备脚本按该值检查，保留原创世和历史。

| 方案 | 普通邻居 | 主动发送交易正文的邻居 |
| --- | --- | --- |
| N0 | 8 | 3 |
| N1 | 8 | 4 |
| N2 | 12 | 3 |
| N3 | 12 | 4 |
| N4 | 16 | 4 |

委员会直连和备用连接另外保留。`nested-v1` 保留原先8个邻居的拓扑，再扩展到12和16个邻居，较低连接数的全部边继续保留。同一连接数使用同一图和入口顺序，旧版拓扑生成规则不变。

## 准备和分发

本机生成配置，不联系服务器：

```bash
python3 -B ansible/scripts/cluster_matrix.py prepare \
  --nodes /path/to/nodes.json --output /path/to/matrix100 --cluster thread-network-100
```

生成15个设置文件、三份网络图、三份 Ansible inventory 和 `matrix.json`。密码仍通过外部连接文件或环境变量提供。

沿用 `vdf_prepare.yml`、`vdf_build.py`、`cluster_release.py`，在与服务器兼容的 Linux 环境编译、回归、打包一次。包包含新节点、sender、work_prepare、依赖库和校验清单。控制服务器分发一次：

```bash
python3 -B ansible/scripts/cluster_matrix.py stage \
  --matrix /path/to/matrix100/matrix.json \
  --release-id thread-network-RELEASE --package /path/to/release.tar.gz \
  --package-sha256 PACKAGE_SHA256 \
  --extra-vars-file /path/to/connection-env.json --output /path/to/results/stage-001
```

后续运行使用已分发的包，只切换配置、恢复测试目录和启动节点。矩阵目录的文件锁阻止同一套配置同时启动两次实验。

## 运行指定组合

复用65轮账本、100份身份和各节点 Work 文件，每轮从同一快照恢复，复用签名交易。脚本检查 Work T、抽组参数、账本高度和校验值。

```bash
python3 -B ansible/scripts/cluster_matrix.py run \
  --matrix /path/to/matrix100/matrix.json --case B-N3 --phase screen --rate 10000 \
  --release-id thread-network-RELEASE --package /path/to/release.tar.gz \
  --package-sha256 PACKAGE_SHA256 --sender /path/to/release/bin/sender \
  --work-snapshot /path/to/history-v2-001/snapshot.json \
  --dataset /path/to/dataset/transactions.bin \
  --dataset-genesis /path/to/dataset/transactions.bin.genesis.json \
  --dataset-manifest /path/to/dataset.json \
  --extra-vars-file /path/to/connection-env.json --output /path/to/results/B-N3-001
```

`screen` 测量70秒，`final` 测量300秒，另有2秒交易预热和最多5秒等待提交。默认10000 TPS，300秒至少需要3,020,000笔签名交易。调整发送速率时，数据不足会直接报错。节点时钟差检查沿用20ms上限，内部 `clock-sync=0` 与上一版相同，服务器提前通过 NTP 同步。

先测 A-N0、B-N0、C-N0 选择线程安排；随后固定线程安排测试 N1、N2、N3，必要时测试 N4。最后对选定组合运行 `--phase final`。单次命令只运行指定组合。

从发送第15秒开始统计，每15秒检查 TPS 和积压。TPS 低于发送速率的95%且积压持续增加，连续满120秒后停止；恢复后重新计时。2026-12-03 起，原有两个窗口的配置也需满足这项时间要求，70秒筛选运行完整时长。每轮保留版本、参数、日志、节点统计及核对结果，沿用 Ansible 停止节点和清理本轮数据库的流程，保留历史快照和签名数据。

## 结果

`matrix-result.json` 汇总 TPS、确认时间中位数、重组次数、积压增长和测量时间。完成300秒、TPS≥10000、确认时间中位数≤1000ms、积压增长≤原有每秒10笔阈值，且交易及账户核对通过，才记录 `five_minutes_passed=true`。70秒筛选结果单独保存。

节点状态增加 `compute_pool`、`work_verify_pool`、`tx_postprocess_pool`：线程数、活动任务数、各队列长度、完成任务数、累计排队毫秒和任务执行毫秒。执行时间包括锁等待，CPU 用量继续使用进程 CPU 统计。A 的前两个字段指向同一池，分析时只计一次。

原始采样继续保存上述字段，`resources.execution_pools` 汇总测量期间队列任务数、耗时增量和最大队列长度；共享的 Work 池标为 `shared_with`。`resources` 另有 CPU、Work 验证次数、网络流量及数据库耗时，交易验签次数保留在原始采样中。发负载前核对实际线程数、正文发送数和委员会转发开关。
