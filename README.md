# Chain

C++20 区块链原型，使用 Boost.Asio、libsodium、默克尔树、RocksDB 和 evmone。支持账户转账、并发验签、原子状态落库、分叉恢复与以太坊虚拟机（Ethereum Virtual Machine，EVM）合约部署和执行。

当前 Chain 运行实现已恢复到 `933905448951c600156a8ad2a0b3c3a895916fb5` 的无学习模型基线，沿用四时间戳/中位数时钟同步及固定轮次候选收集。通过新的提交保留完整 Git 历史；FISCO 3.7.3 的 [原生转账驱动](Test/Fisco/Aligned/README.md)、[容量测试方法](Test/Fisco/Capacity/README.md) 和 [60 秒三次复测](reports/2026-10-27-fisco-long/REPORT.md)继续保留。切换范围和验证见 [基线恢复记录](reports/2026-10-28-no-model/REPORT.md)。

新增 [Windows 学术聊天室](Classroom/README.md)：创建链、加入链、分享邀请、普通账户转账和 Solidity 链上聊天。可保存多条命名链，使用创世指纹区分同名链，任一时刻只运行选中链的一个节点；切换时保留各链账本和聊天记录。所有成员可聊天、创建讨论分组和邀请加入，支持 IPv4/IPv6。桌面应用采用独立网关与桌面壳，节点继续沿用无学习模型基线。

下载 [NornV2 V1.0 Windows x64 完整桌面包](https://github.com/AdamRitz/Chain/releases/tag/v1.0.0)。蓝白聊天界面支持群聊搜索、消息记录、创建链、加入链和分享邀请；支持钱包退出登录、新建、导入、切换及加密备份，每链保存使用的钱包与账本。新建 v3 聊天室将大额储备存入普通合约，新成员通过持钥证明自动申请启动金，再由本人签名一次领取，无需人工分币。

V1.0 将当前源码保存为 `v1.0.0` 标签。Windows 安装包使用最新聊天界面，桌面启动器、节点、网关、网络助手、合约和运行库沿用 [v0.4.4](https://github.com/AdamRitz/Chain/releases/tag/v0.4.4) 的已发布组件；这些运行组件的源码对应 `v0.4.4`。文件校验值见 Release 附件 `runtime-manifest-1.0.0.json`。既有钱包、链数据与历史 Release 继续保留。

修改前阅读 [MODULE_GUIDE.md](MODULE_GUIDE.md)。合约操作与分叉规则见 [EVM_GUIDE.md](EVM_GUIDE.md)，最新性能测试见 [十节点吞吐量复测](reports/2026-10-14-ten-node/REPORT.md)，前次优化见 [传播、同步与执行优化](reports/2026-10-13-throughput/REPORT.md)，合约接入测试见 [分叉与 EVM 报告](reports/2026-09-16-fork-evm/REPORT.md)。

同父块候选按交易数、哈希排序。分支按累计有效交易数、高度和链头哈希比较，在 256 块窗口内通过原子回滚与重放收敛。每秒交易数（Transactions Per Second，TPS）统计完成执行与同步落盘的交易。

## 构建与测试

历史 Work、委员会公开承诺和揭露、五人连续出块的新模式见 [WORK_ELECTION_GUIDE.md](WORK_ELECTION_GUIDE.md)。新建链的 Work 迭代次数为 3000000，默认抽查 4 组、每组连续 16 周期；参数由创世配置保存。

新链可在创世配置中启用基于类群 VDF 的五节点出块选择，参数、证明编码、运行规则及 Ansible 部署步骤见 [VDF_GUIDE.md](VDF_GUIDE.md)。未启用 VDF 的已有链继续使用原有规则。构建新增 GMP/GMPXX 依赖；Windows MSYS2 UCRT 安装 `mingw-w64-ucrt-x86_64-gmp`，Ubuntu 安装 `libgmp-dev`。

区块传播支持短 ID、验证后立即转发、按优先级发送和换节点补传。参数与消息格式见 [PROPAGATION_GUIDE.md](PROPAGATION_GUIDE.md)；1000 个以上节点的固定连接图、一次构建分发、Ansible 启停和压测见 [ansible/CLUSTER.md](ansible/CLUSTER.md)。

委员会可通过 `--committee-tx-relay 0` 停止主动传播未打包交易，普通节点继续传播；交易接收、验签、紧凑区块及缺失交易回复照常执行。压测入口增加 `--ingress-exclude-committee`，自动把交易交给普通节点，并提前避开已确定的下一届名单。配置和对照方法见 [Ansible 说明](ansible/CLUSTER.md#委员会停止转发交易)。

Work 默认在本机当班出块时暂停，交班后继续计算和补齐历史，可用 `--work-pause-while-producing 0` 关闭。发块使用确定的单调时间调度，保留已经到期的任务，并在发布前复查父块和出块资格。Work T、抽查分组、200毫秒区块时间和满块提前发送规则沿用原参数。实现与本地检查见 [验证记录](reports/2026-12-01-producer-load/REPORT.md)。

本机 Windows 环境：

```powershell
$env:PATH = 'D:\Software\Code\Language\MinGW64\ucrt64\bin;' + $env:PATH
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release `
  '-DCMAKE_CXX_COMPILER=D:/Software/Code/Language/MinGW64/ucrt64/bin/g++.exe' `
  '-DCMAKE_C_COMPILER=D:/Software/Code/Language/MinGW64/ucrt64/bin/gcc.exe' `
  '-DCHAIN_BOOST_DIR=D:/Project/Includes/boost_1_91_0' `
  '-DPython3_EXECUTABLE=D:/Software/Code/Tool/Anaconda/python.exe'
cmake --build build -j 4
ctest --test-dir build --output-on-failure
```

十一项基线测试覆盖原生交易、账户状态、网络复制、钱包、分叉恢复、EVM 合约和实验测量接口。全部使用新数据库。运行前安装 `Experiments/requirements.txt`，其中进程采样使用 `psutil`，图表使用 `matplotlib`。再次运行网络测试时，通过 `CHAIN_TEST_DATA_ROOT` 设置新的测试目录。

学习模型、候选策略及其专属测试源码保留为历史研究资料，当前节点和默认 CMake 测试不编入这些模块。复现模型实验需构建对应报告记载的历史提交，说明见 [时间模块说明](Time/README.md)。当前节点使用原有 `--clock-sync`、`--round-ms`、`--candidate-ms` 参数；模型版本的 `--clock-control`、`--clock-model`、`--round-scheduler` 等参数不适用于当前基线。

Ubuntu 24.04 构建与回归入口：

```bash
bash scripts/Build-Linux.sh --install
```

## 五组多节点实验

时间同步、实时性、吞吐量、节点规模、故障恢复使用统一入口，详细配置和测量定义见 [EXPERIMENTS.md](EXPERIMENTS.md)。节点清单参考 `Experiments/cluster.example.json`，后续扩容只需增加清单条目和测试规模。

```bash
python Test/Experiments.py --local 3 --bin build --plan Experiments/smoke.json --work experiment-results/smoke-001
python Test/PlotExperiments.py --work experiment-results/smoke-001
```

本机快速配置覆盖 11 个用例并输出 PNG/SVG 图。正式计划适用于十台独立服务器，使用 `--inventory Experiments/cluster.local.json` 替换 `--local 3`。Linux 网络延迟、丢包和隔离实验在配置的网卡上运行。

## 建立测试链

已有 Work 历史可用 `cluster_quick.py prepare/test --test-funding` 定期给测试钱包发余额，默认每 160 块发放一次。新钱包仍正常签名交易，可复用旧创世、节点身份和 VDF，无需重新计算历史。节点参数、金额及间隔设置见 [测试链自动发放](ansible/TEST_FUNDING.md)。

生成已签名交易，同时生成创世资金配置：

```powershell
New-Item -ItemType Directory -Path bench-results -Force
build/sender.exe --prepare bench-results/transactions.bin --count 500000
```

输出 `transactions.bin` 与 `transactions.bin.genesis.json`。配置只记录公钥和初始余额，每个测试账户默认分配 1,000,000,000 个最小单位。`--balance` 和 `--base-fee` 可设定分配与基础费，基础费默认零。

启动生产者：

```powershell
build/boost.exe --data data/accounts-leader --genesis bench-results/transactions.bin.genesis.json `
  --bind 127.0.0.1 --port 8089 --io-threads 2 --shared-compute 1 --compute-threads 2 --block-ms 50 --sync 1
```

另一个终端发包：

```powershell
build/sender.exe --file bench-results/transactions.bin --count 500000 --port 8089 --batch 128 --connections 8
build/sender.exe --stats --port 8089
```

跟随节点使用相同创世配置：

```powershell
build/boost.exe --data data/accounts-follower --genesis bench-results/transactions.bin.genesis.json `
  --port 8090 --produce 0 --seed 127.0.0.1:8089
```

重启已有账户数据库时，程序读取库中保存的创世配置。显式提供 `--genesis` 时检查与数据库一致。全新数据库省略创世配置时，初始资金总量为零。

## 钱包、转账和查询

```powershell
New-Item -ItemType Directory -Path secrets -Force
build/sender.exe --create-wallet secrets/alice.wallet.json
build/sender.exe --create-wallet secrets/bob.wallet.json
```

复制输出的公钥，创建 `genesis.local.json`：

```json
{
  "base_fee": 1,
  "accounts": [
    {"public_key": "替换为 Alice 的公钥：64 个十六进制字符", "balance": 1000000}
  ]
}
```

用该配置和新的数据目录启动节点，再查询或转账：

```powershell
build/sender.exe --account <Alice公钥> --port 8089
build/sender.exe --wallet secrets/alice.wallet.json --receiver <Bob公钥> --amount 100 --nonce 1 --port 8089
```

`--nonce` 是账户上一笔已确认序号加一；`--amount` 使用正整数最小单位。钱包模式默认发送一笔，`--count` 可生成连续序号的多笔交易。交易池允许最多领先已确认序号 4096 的未来交易，批量发送需结合确认进度控制数量。钱包文件保存明文种子，存放于 `secrets/`；该目录及 `*.wallet.json` 已加入忽略规则。

基础费在确认时扣除并销毁，自转和互转遵循相同收费规则。资金分配和基础费由创世块绑定，新公钥账户余额从零开始。

## 常用节点参数

| 参数 | 默认 | 作用 |
|---|---:|---|
| `--data` | `data/accounts-v7` | 账户和合约数据库目录 |
| `--genesis` | 已有库读取保存的配置；新库空分配 | 初始资金和基础费 |
| `--io-threads` | 2 | 网络输入输出（Input/Output，I/O）线程 |
| `--shared-compute` | 1 | 交易验签、区块交易验签和 Work 数学验证使用共享计算池 |
| `--work-compute-percent` | 100 | 本机按整组生成 Work 的概率，0～100%；缺少本轮抽查组时不发选举票，见 [Work 说明](WORK_ELECTION_GUIDE.md#本机计算比例) |
| `--compute-threads` | 2 | 共享计算池线程数 |
| `--verify-threads` | 2 | `--shared-compute 0` 时的交易签名验证线程数 |
| `--candidate-threads` | 1 | 区块、候选和摘要处理线程 |
| `--block-verify-threads` | 2 | `--shared-compute 0` 时的区块交易分片验签线程数 |
| `--query-threads` | 1 | 有界查询线程池 |
| `--signature-cache` | 524288 | 验签摘要容量，按 16 桶向上取整 |
| `--recent-tx-cache` | 131072 | 近期完整交易数量，自动扩展原生交易字节预算 |
| `--recent-tx-bytes` | 33554432 | 近期完整交易字节预算；按参数出现顺序覆盖 |
| `--sync-window` | 8 | 节点统一同步窗口，可配置 4..64 块 |
| `--block-ms` | 50 | 凑交易等待目标，可执行交易满块时提前触发 |
| `--max-block-txs` | 6000 | 每块交易上限，可配置至 10000，单块字节预算同时生效 |
| `--max-pending` | 32768 | 待验证任务上限，满时暂停连接读取 |
| `--max-pool` | 200000 | 交易池容量 |
| `--sync` | 1 | 同步写入预写日志（Write-Ahead Log，WAL） |
| `--db-profile` | 0 | 每 64 次实际数据库写入抽样一次，拆分日志、内存表和限流耗时 |
| `--produce` | 1 | 是否由本机生成区块 |
| `--seed` | 空 | 同步节点的地址与端口 |
| `--run-seconds` | 持续运行 | 到时退出 |
| `--metrics` | 空 | 保存退出统计 |

先加载 `config.yaml`，再由命令行覆盖。默认监听本机回环地址。

### 计算线程与 Work 验证

启用 Work 选举并参与出块时，默认有 9 个应用工作线程：

| 工作 | 线程数 |
|---|---:|
| 网络收发 | 2 |
| 区块和摘要处理 | 1 |
| 查询 | 1 |
| 出块与链状态主循环 | 1 |
| Work 生成和聚合 | 1 |
| 选举事件处理 | 1 |
| 共享计算池 | 2 |
| 合计 | 9 |

进程主线程以及 RocksDB 等库的内部线程另计。交易验签、区块内未验签交易和 Work 证明共用计算池；`--shared-compute 0` 恢复两个独立交易验签池，Work 数学验证继续使用计算池。

普通交易每个计算任务最多处理 128 笔，区块内未验签交易每个任务最多处理 64 笔，Work 每个任务验证一组证明。区块任务优先；连续执行 8 个区块任务后，执行一个普通任务，交易任务和选举任务轮转。区块引用正在验证的选举票时，提高该票尚未执行的证明组的优先级，并复用同一次验证结果。

Work 验证排队及执行期间，后台 Work 生成在计算检查点暂停，保留已计算的中间结果，验证结束后继续。区块和选举事件通过回调接收验证结果，计算线程不等待同一池中的子任务。

Ansible 配置见 [work_compute.example.yml](ansible/work_compute.example.yml)。把其中的键合并到本轮测试变量的 `chain_cluster_node_settings`，保留已有的交易、区块和时钟设置。历史测试脚本的默认参数保留原样，复现旧版本时使用对应的部署包和参数。

### 交易打包与发块时间

发块时按余额、连续 nonce、Gas、字节上限和 `--max-block-txs` 选择交易，全部装入当前区块。例如每块上限 6000 笔、当前可打包 4500 笔时，区块包含 4500 笔。超出容量的交易留在池中等待后续区块。

达到交易数量上限时可以提前发块。普通模式在 `--block-ms` 等待结束时打包；时间轮次模式在本轮结束前 `--candidate-ms` 开始打包。VDF 链按创世配置的时间片调度，200 ms 时间片在第 188 ms 开始打包。每个时间片最多生成一个本地区块。

```powershell
build/boost.exe --data data/packing --genesis bench-results/transactions.bin.genesis.json `
  --max-block-txs 6000 --round-ms 50 --candidate-ms 12 --sync 1
```

也可在启动配置中调整，命令行参数优先：

```yaml
node:
  max_block_txs: 6000
  block_ms: 50
  round_ms: 50
  candidate_ms: 12
```

## 性能测试

```powershell
python Test/RunBench.py --bin build --work bench-results/account-run `
  --count 500000 --repeats 3 --suite node --threads 8 24
```

使用外部数据集时，同时提供匹配的 `--genesis`，或保留数据文件旁的 `.genesis.json`。脚本在计时结束后核对所有账户余额、序号和供应总量。`--suite replica --count 100000` 测试同机两节点都保存完成的速度。

新旧版本交替对比：

```powershell
python Test/CompareAccounts.py --before-bin <旧版本构建目录> --after-bin build `
  --dataset <同一份交易文件> --genesis <匹配的创世配置> `
  --work bench-results/compare --count 500000 --repeats 3 --threads 8 24
```

两版使用同一个新发送端和相同交易字节。`local_commit_tps` 从首批交易接收到最后一次本地提交计时；发包速率、包含客户端启动的速率、低负载延迟分别记录。

## 数据格式与升级

当前使用 `SchemaVersion=7`。普通交易保持 176 字节。EVM 输入附加在区块交易区之后并参与交易哈希与签名，单块最多 2 MiB。原生账户、合约账户、回执和区块回滚记录共同保存。合约账户元数据、代码与存储槽独立保存，提交只写变化项。交易哈希索引保存 8 字节高度和 4 字节块内位置，确认观测直接复用此索引，完整交易从区块读取。

本版本使用新的数据目录和创世配置，保留版本 2、3、4、5、6 的已有账本。历史性能资料按原日期保留。

后续重点：萤火虫同步与共同轮次、最终确认条件、原生交易的链标识签名、候选公平性、合约执行优化和多机测试。Git 提交和同步流程见 [GIT_SYNC.md](GIT_SYNC.md)。

## 2026-10-14 代码优化

交易接收使用成功落盘后发布的账户镜像；交易池为连续序号预留容量；候选与同步块有独立处理预算。分叉通过块头查找祖先、共享已解析块体，并按变化键恢复失败状态。详细记录见 [本轮修改](reports/2026-10-14-tps-code/REPORT.md)。

原生发送器可加 `--reliable 1`，按接收反馈重试忙碌交易。固定速率新旧对照继续使用原有报文和相同发送方式，可靠发送的结果单独记录。当前常规性能计划固定十个节点，预热 2 秒、测量 10 秒、各档一次。

## 2026-10-14 六项本地优化

账户按公钥固定排序，每轮每账户取一笔连续交易；分支低排名复用检查结果；验签合并相同内容的并发请求；摘要重建和查询在有界工作池运行。节点统一管理同步来源，已收到的连续后继使用一个原子批次提交。原生可靠发送支持 `--window 4`，状态反馈保持请求顺序。

正式吞吐量测试使用 `Test/Experiments.py --inventory <十台服务器清单>`。默认按每秒 20,000、30,000、40,000、50,000、60,000 笔顺序短测，使用相同签名数据和同步落盘设置。每轮停止节点、保存结果和日志后删除测试数据库；本地运行正确性回归。参数对照见 `EXPERIMENTS.md`，本次十台实测见 [短测与版本对照](reports/2026-10-14-six-ten/REPORT.md)。

结合实际测试代码与六份时间线的后续方案见 [TPS 瓶颈审阅](reports/2026-10-14-tps-review/REPORT.md)：优先处理分支择优、候选队列、连续提交与增量清池，附代码位置、实测数据、图表和验收指标。

版本化发布、Ansible 一键对照测试、进程所有权核对、数据库回收及滚动回退见 [Ansible 部署说明](ansible/README.md)。

## 2026-10-14 按瓶颈方案实施

完整分支先按累计交易数、高度与哈希排序，每次调度采用一个有效最优分支。摘要和补传按消息数预留独立容量；完整区块按全部字节合并在途工作。提交前比较已收到的更优分支，连续后继复用原子批次。重组只刷新变化账户的交易池，链头在落盘成功后发布小快照，读块和回复编码使用现有查询工作池。

全部十一项本地回归已通过。模块、容量、计数和后续验收见 [本地修改记录](reports/2026-10-14-tps-local/REPORT.md)。区块容量、线程、缓存和同步写入默认值沿用前次参数；新增 `--db-profile` 与实验计划 `parallel_ingress` 均默认关闭。

十台服务器五档短测已完成，最高 48,562 TPS，全部最终状态核对通过。4 万档相对上次短测提升 17.6%，5 万档变化 -3.0%，6 万档仍有积压。数据库按轮清理、节点已停止；图表、原始记录和轮次等待分析见 [本版本十台实测](reports/2026-10-14-a5-ten/REPORT.md)。
