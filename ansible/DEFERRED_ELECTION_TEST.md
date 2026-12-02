# 出块期间暂停 Work，选举结果隔一轮生效

`work_election_version: 3` 使用以下规则：

- 第 i 轮收集的完整选举票用于第 i+2 轮。第 i+1 轮留给验证。
- 收集、签名检查和完整票提交仍使用原来的时间限制。第一个阶段的票在第 80～99 个时间片写入区块，第二个阶段在第 120～139 个时间片写入；第 140 个时间片关闭集合。
- 当前出块者检查票的签名、参数、抽样位置和历史区块哈希，然后保存完整票。VDF 方程由后台验证，错误证明只使提交者落选。当前交易区块不因候选人的错误方程被撤回。
- 集合关闭后，按分数从小到大验证，找到五个有效候选人就停止。第 i 轮不足五人时，第 i+2 轮沿用第 i+1 轮委员会。
- 验证结果绑定整份候选集合和所在分支。第 i+2 轮开始前必须得到验证结果，不能使用尚未验证的名单。新节点同步或重启时从历史区块恢复资料并验证。
- 当班时暂停自己的 Work 生成和聚合，也暂停启动新的候选人 Work 验证任务。已经运行的一组验证完成后停止，交班后继续。暂停的任务留在队列中，不占用共享计算线程等待。
- 第一轮和第二轮使用创世委员会。只有一个成员的启动链继续计算，避免无人交班时永久暂停。

候选资料最多保留 2048 张完整票，每个区块最多新增 10 张、256 KiB。普通区块不会重复携带已经保存的票。此版本会保存收到的候选票，证明字节数应与 TPS、确认时间一起记录。验证缓存保存整轮结果及整票结果，不新增单组 Work 缓存。

## 复用现有百节点资料

已有创世为版本 2 时，所有节点使用相同的 `--work-deferred-start-round R`，从未来的第 R 轮升级为版本 3。创世、历史区块、T=3000000、四组×16周期、身份和已计算的 Work 保持原值。数据库保存升级轮次，重启自动恢复；传入冲突值会拒绝启动。不能把升级点放在已有历史中。

以下命令只生成配置，不连接服务器：

```bash
python3 ansible/scripts/cluster_matrix.py prepare \
  --nodes /path/nodes.json --output /path/deferred100 \
  --cluster deferred-election --deferred-start-round 66
```

`66` 适用于现有高度 10402、每轮 160 块的快照。其他快照取其当前轮次加一。各项配置都保留委员会停止转发交易的设置；B-N0 使用交易计算池 2 线程、独立 Work 验证 1 线程、8 个普通邻居、3 个交易正文发送目标。

沿用 `cluster_matrix.py stage/run` 的参数，将 `--matrix` 指向新生成的 `matrix.json`，将发布包换成此次构建的包。`--phase screen` 测 70 秒，`--phase final` 测 300 秒。两者都复用快照、身份和签名交易，连续两个 15 秒窗口吞吐低于输入的 95% 且积压增长时结束。

顺序：本机修改和相关检查 → 单台 Linux 编译、打包、核对恢复 → 分发百台并运行。编译只在准备机进行一次。百节点启动后，输入交易前检查每台节点的升级轮次、当前协议版本、计算线程和交易转发设置。发送交易前先等升级后的选举名单实际生效；这段准备时间另计。70 秒和 300 秒从发送交易开始计时。

新增统计：`work_election_target_epoch`、`work_deferred_start_round`、`work_verification_paused_for_block`、`work_next_committee_verified`。原有计算线程池等待、运行时间及出块迟到统计继续记录。

## 30 分钟测试

使用 `cluster_quick.py prepare/test --duration 1800 --rate 10000 --warmup 2`，并传入同一份 `plan-8.json`、`B-N0.json`、发布包和 Work 快照。所需签名交易为 18,020,000 笔，文件大小 3,171,520,000 字节。使用新钱包的交易文件时，加上 `--test-funding`，从快照之后定期给新钱包发放余额，保留旧创世和历史 Work。开关默认关闭，关闭时仍要求交易钱包与原创世分配一致。参数及规则见 [测试链自动发放](TEST_FUNDING.md)。

加上 `--timeline-compression gzip` 后，全部统计记录写入 `timeline.jsonl.gz`，每次采样的字段和采样频率保持原值。`latest-timeline.json` 保存最新一条完整记录，便于查看进度。默认仍生成 `timeline.jsonl`。绘图程序支持两种格式。

每台节点启动前按 `1 GiB + 交易数 × 1024` 字节检查空闲空间；本例为 19,526,221,824 字节。控制机另存交易文件和压缩统计。保持两个 15 秒窗口、95% 吞吐阈值和积压增长的提前停止条件；结束后保存记录，核对进程已退出，再清理本轮数据库。

## 单台编译与打包

源代码按原来的 `vdf_source.py stage` 放入新发布目录。随后运行：

```bash
python3 source/ansible/scripts/vdf_build.py \
  --release-dir /opt/chain-vdf/releases/vdf/NEW_RELEASE \
  --run-id build-001 --python /opt/chain-vdf/setup/venv/bin/python \
  --jobs 2 --validation-profile deferred-election \
  --rocksdb-dir /opt/chain-vdf/releases/vdf/continuous32-001/cmake/RocksDB
```

该选项只编译节点、发送器、Work 工具和五个检查程序，运行五项 C++ 检查及一次本机网络换届检查。构建记录保留 `complete: false`，并明确记录 `validation_profile: deferred-election` 和六项检查名称；打包器只接受这份固定检查集合，不把它记为全部测试通过。默认 `full` 的构建规则保持原样。
