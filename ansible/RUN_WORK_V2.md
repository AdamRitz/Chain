# Work 聚合证明部署与测试

新链参数使用 `vdf.work_proof_version=2`、`vdf.work_election_version=2`，默认每 16 轮生成一份证明，选举时抽查四个完整组。`work_groups` 控制抽查组数，`work_group_size` 控制每组连续周期数；允许 1～32 组、每组 1～64 周期，总数最多 256。每轮 160 块、每块 200 ms、五人各连续出 32 块。先收集分数空间前 5% 的票，排序验证；不足五人时扩大到前 15%，再次排序验证。完整阶段时间见 [Work 选举说明](../WORK_ELECTION_GUIDE.md)。

用户已确认正式 Work VDF 迭代次数为 **3000000**。入口读取同目录 `work-parameters.json`，要求 `confirmed_by_user=true`、`work_iterations=3000000`，同时检查已有创世配置和快照。此前速度对比和预计算使用 65536，两套数据分开保留；原小 T 入口已停用。

同一文件可以设置 `work_groups`、`work_group_size` 和 `work_election_version`，新建时省略则为 4、16、2。例如 `{"confirmed_by_user":true,"work_iterations":3000000,"work_groups":4,"work_group_size":16,"work_election_version":2}`。这些值写入创世配置并参与链 ID；改变参数需要新的创世和对应历史，已有快照参数不一致时入口会停止。下文默认服务器目录记录此前 4×8 版本的部署位置；4×16 版本使用独立准备目录和对应的发布包。

## 一键入口

入口支持 `CHAIN_WORK_ROOT`、`CHAIN_WORK_PROFILE`、`CHAIN_WORK_RELEASE` 三个环境变量，分别选择准备目录、100 节点计划目录和发布版本。默认值保持下文原部署路径；发布包名称为 `$CHAIN_WORK_RELEASE.tar.gz`。Python 和 Ansible 可通过 `CHAIN_WORK_PYTHON`、`CHAIN_WORK_ANSIBLE` 指定。各准备目录独立保存 `work-parameters.json`、`build-completed.json`、`package.json`、`controller-tools` 和 `history-v2-001/snapshot.json`。

本次 4×16、选举版本 2 的本地历史已完成，目标目录为 `/opt/chain-work-group16-3000000-20261129`。上传后先用服务器的 RocksDB 导入 `ledger-kv.bin`，逐项核对键值，再更新账本归档及 `snapshot.json`；VDF 文件继续复用。准备好发布包后可按以下方式运行离线恢复准备；`RELEASE_ID` 必须与该目录已验证的包名称一致：

```bash
CHAIN_WORK_ROOT=/opt/chain-work-group16-3000000-20261129 \
CHAIN_WORK_RELEASE="$RELEASE_ID" \
bash /opt/chain-work-group16-3000000-20261129/run-tps.sh prepare-snapshot check-group16-001
```

同样的环境变量用于 `test`。未设置覆盖变量时仍使用旧目录和 `work-group-001`，因此新目录的控制脚本应显式保存对应的根目录与发布版本。

脚本为 `ansible/run_work_100_v2.sh`，部署在控制机的 `/opt/chain-work-group-3000000-20261129/run-tps.sh`。节点源码保存在 `/opt/chain-vdf/releases/vdf/work-group-001/source`，部署和历史准备脚本保存在新目录的 `controller-tools`。部署包为 `/opt/chain-work-group-3000000-20261129/work-group-001.tar.gz`。完整编译、回归和打包成功后，脚本要求同目录的 `build-completed.json` 中 `ok=true`，读取 `package.json` 的 SHA256，再校验并解包。

```bash
# 离线生成新创世配置和 100 个身份。
bash /opt/chain-work-group-3000000-20261129/run-tps.sh prepare work100-v2-001

# 只使用当前控制机：五个节点生成真实历史，再生成全部身份的 Work。
bash /opt/chain-work-group-3000000-20261129/run-tps.sh prepare-history work100-v2-001

# 离线检查重复恢复和每个身份的归档。
bash /opt/chain-work-group-3000000-20261129/run-tps.sh prepare-snapshot check-v2-001

# 100 台开启后分发一次，依次测试 10000、11000 TPS，每档测量 70 秒。
bash /opt/chain-work-group-3000000-20261129/run-tps.sh test

# 修改档位和测量时间。
CHAIN_WORK_RATES="9000 10000" CHAIN_WORK_DURATION=70 \
bash /opt/chain-work-group-3000000-20261129/run-tps.sh test
```

`test` 是唯一连接测试服务器的模式。默认档位为 10000、11000 TPS；每档预热 2 秒、测量 70 秒、等待排空 5 秒。`CHAIN_WORK_RATES` 接收空格分隔的整数档位，`CHAIN_WORK_DURATION` 设置测量秒数（0.1～3600）。最多 20 个不同档位，每档 1～10000000 TPS，预热和测量交易总数每档最多一亿笔。各档使用同一链和连续交易序号。持续处理不足或账户状态检查失败时停止后续档位。退出时停止测试进程、保存统计和日志、清理本次测试数据库。历史、Work、公钥对应的原始私钥和创世配置保留。

`prepare-history` 在本机生成至少 `work_groups * work_group_size + 1` 轮区块，新链默认 65 轮，保存到独立历史目录。随后使用部署包内的 `work_prepare` 验证已有组并生成缺失记录，校验每个身份的历史摘要、输出链接和组记录，最后写入 `snapshot.json`。中途完成历史但 Work 尚未生成完时，可用相同命令继续。已经完成且参数一致的快照直接用于后续测试。五节点准备历史只要求共同链继续出块，五人未同时进入分数范围时由原委员会出块。

旧版 `history-001` 的账本和证明继续保留。版本 2 的创世参数改变链标识，因此本轮生成独立历史。数据库恢复保留原创世时间和身份；启动后等待新的五人名单生效，再开始发送交易，超时为 180 秒。

## 单机发布包准备

全量 Linux 编译和 CTest 完成后，控制机打包一次：

```bash
python -B "$SOURCE/ansible/scripts/cluster_release.py" \
  --release-dir /opt/chain-vdf/releases/vdf/work-group-001 \
  --runtime-dir "$RUNTIME" \
  --output /opt/chain-work-group-3000000-20261129/work-group-001.tar.gz
```

包内包含节点 `boost`、发送程序 `sender`、预生成工具 `work_prepare`、运行库、源码和回归记录。控制机可先检查并解包；这一步不启动节点：

```bash
python -B "$SOURCE/ansible/scripts/stage_release.py" \
  --archive /opt/chain-work-group-3000000-20261129/work-group-001.tar.gz \
  --release-root /opt/chain-work-group-3000000-20261129/controller \
  --release-id work-group-001 --sha256 "$PACKAGE_SHA256"
```

集群分发沿用 `stage.yml`，每台接收同一个已验证的包，不在各节点编译。单机只分发时，库存仅写入当前这一台，并指定 `--limit`：

```bash
ansible-playbook -i single-host.json "$SOURCE/ansible/stage.yml" \
  --limit controller --extra-vars @release.json
```

其中 `release.json` 含 `chain_release_id`、`chain_package`、`chain_package_sha256`，连接信息使用既有外部配置。速度对比使用 [独立 VDF 测试入口](RUN_VDF_BATCH_BENCHMARK.md)。

## Work 数据与恢复检查

`anchors.json` 包含 `proof_version: 2`、`work_groups` 和 `work_group_size`；工具命令保持：

```bash
work_prepare --anchors history-v2-001/anchors.json \
  --identities prepared/work100-v2-001/identities.json \
  --out history-v2-001/work-cache --threads 2
```

每个身份在 `work-vdf/<chain>/<pk>/<T>/` 下保存：

| 文件 | 内容 | 字节数 |
| --- | --- | ---: |
| `outputs-v2/<round>-<anchor>.output` | 周期、区块摘要、上一输出、本轮输出 | 246 |
| `groups-v2/<group>-<lastAnchor>.group` | L 轮摘要、组前输出、L 个输出、聚合证明 | `214 + 132 * L`，L=16 时为 2326 |

65 轮每个身份保存 65 个输出、4 份组证明，原始数据为 `65 × 246 + 4 × 2326 = 25,294` 字节；100 个身份共 2,529,400 字节，归档和文件系统占用另计。末尾一轮未组成完整组，恢复时重新计算该输出。运行统计 `work_completed=64` 表示经过四份组证明验证的完整历史；百节点测试要求每节点至少 `work_groups * work_group_size` 轮，同时核对证明版本、选举版本和组参数。

快照检查核对创世参数、历史摘要和归档 SHA256，按创世组长度检查每组的轮次顺序、区块摘要、前一输出及全部输出。节点启动后验证组证明的数学等式。每台服务器只接收自己的 Work 归档和私钥。
