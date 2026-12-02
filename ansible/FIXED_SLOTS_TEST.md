# 固定时间片与百节点十分钟测试

## 出块规则

一个周期有 160 个时间片，每片 200 ms，固定耗时 32 秒。五名委员按名单顺序各负责 32 个时间片，每人最多出 32 块。没有区块的时间片直接跳过；下一位委员在自己的时段开始出块，连接当前已验证的父块。不会代替上一位补块，也不会因为本机处理慢而提前接管。

设升级周期为 `r0`，起始时间片为 `s0`，区块中的时间片为 `s`：

```text
round = r0 + (s - s0) / 160
offset = (s - s0) % 160
producer_index = offset / 32
```

区块高度仍逐块递增，slot 可以跳跃。生产者签名、父块、slot 和名单共同决定区块是否有效。周期结束不要求实际产生 160 块；Work 的周期摘要包含各 slot 的区块哈希和空位标记。第 i 轮的选举资料仍用于第 i+2 轮。自己的 Work 生成和下一届 Work 验证仍避开当班时间。

## 旧测试材料

通过 `--work-fixed-start-round` 和 `--work-fixed-start-slot` 在完整旧周期之后启用新规则。参数保存在节点数据库，并参与网络标识计算；不同配置的节点不会互连。旧创世块、历史块、签名交易和已经生成的 Work 可以继续使用。Work 参数保持 `T=3000000`、每票抽四组、每组十六轮。

测试脚本把起始 slot 设置为启动时刻之后的共同时间片。每次测试从保存的旧历史恢复，使用新目录；不要复用上一轮测试的固定 slot。启动前检查全部节点的规则参数、版本、时钟和 WAL 状态。

已有 `history-v2-001` 快照的高度为 10402，包含 65 个完整周期及下一周期的第一块。先导出高度 10401 的独立副本：

```sh
cmake --build /path/release/build --target snapshot_trim --parallel 2
python ansible/scripts/trim_work_snapshot.py --snapshot /path/history-v2-001/snapshot.json --output /path/history-boundary-001 --bin /path/release/build/snapshot_trim
```

工具校验原文件摘要，在新数据库副本应用第 10402 块已有的完整 undo 批次，恢复该块改动的账户与索引，再核对链头、交易数以及全部 65 个 Work 历史摘要。原快照、创世、身份私钥和 Work 文件保留，Work 无须重算。导出后将测试配置的 `work_snapshot` 指向 `/path/history-boundary-001/snapshot.json`。固定时间片从第 65 轮启用；原矩阵的延后选举参数仍从第 66 轮启用。旧 manifest 没有 `rounds` 字段时，脚本直接按高度计算完整轮数。

## 数据库和线程

- RocksDB 写入关闭 WAL 和同步写，正常停止时执行 Flush。异常退出后从保存的数据恢复，并向其他节点补齐后续区块。
- 状态执行和写入仍按顺序完成，每块和重组用同一个 WriteBatch 提交。成功后发布链头与账户状态。
- 区块查询和交易位置查询用 RocksDB snapshot，网络链头和生产者检查用已发布的内存状态，减少等待数据库提交锁。
- 计算线程负责交易验签。验签后的账户检查、交易池登记、拼包和转发由已有的处理线程完成。
- 保留数据库写入、后台刷盘、压缩、锁等待、交易排队和 Work 验证指标，用于十分钟测试定位积压。

## 编译与测试入口

在 Linux 发布目录运行现有 `vdf_build.py --validation-profile fixed-slots`，通过后用 `cluster_release.py` 打包。只在一台服务器编译；Ansible 向一百台分发同一个包。

配置 JSON 需要以下字段，所有文件路径为控制服务器上的绝对路径：

```json
{
  "matrix": "/path/matrix100/matrix.json",
  "package_manifest": "/path/new-release/package.json",
  "work_snapshot": "/path/history-v2-001/snapshot.json",
  "release_id": "fixed-slots-001",
  "sender": "/path/controller/fixed-slots-001/bin/sender",
  "dataset": "/path/transactions.bin",
  "dataset_genesis": "/path/accounts-genesis.json",
  "dataset_manifest": "/path/dataset.json",
  "extra_vars_file": "/path/connection-env.json",
  "ansible_playbook": "/path/venv/bin/ansible-playbook",
  "python": "/path/venv/bin/python"
}
```

先检查并生成运行计划：

```sh
python ansible/scripts/fixed_slots_test.py prepare --config /path/test.json --output /path/results/prepare-001
```

一百台开启后，分发并运行十分钟：

```sh
python ansible/scripts/fixed_slots_test.py test --config /path/test.json --output /path/results/test-001 --duration 600 --rate 10000
```

也可先用 `stage` 分发，再在 `test` 命令加入 `--staged`。每条命令使用新的输出目录。默认采用 B-N0：交易计算池两个线程，Work 验证一个线程，普通连接八个，交易正文主动发给三个连接；委员会不转发交易，发送端绕开委员会。

测试记录实际 TPS、确认时间中位数、重组、每节点区块高度和积压。持续低于目标并继续积压时提前停止。保留日志、配置、版本、签名数据和 Work 文件；测试数据库由现有按节点核对的清理流程处理。
