# 测试链定期发放余额

`cluster_quick.py prepare/test --test-funding` 开启自动发放。默认关闭；开启后给本次交易文件的全部测试钱包发放余额，每 160 块每个钱包增加 1,000,000,000。200 ms 出一块时约为 32 秒一次，区块暂停时发放也暂停。金额和间隔可用 `--test-funding-amount`、`--test-funding-interval-blocks` 调整。

搭配已有的 `--work-snapshot` 使用：保留原创世、历史区块、节点身份和 Work；从快照高度加一开始发放。新钱包继续使用自己的私钥签名交易，无需为钱包变化重新计算 VDF。交易序号仍须递增，余额自动补充不会使旧交易可以重复提交。

在原来的快速测试命令中添加：

```bash
--work-snapshot /path/snapshot-source.json --test-funding
```

控制机生成 `test-funding.json`，Ansible 将同一份文件分发到所有节点。发送交易前会确认每个节点的配置一致且已经发放过余额。测试结束时按各节点的区块高度核对发放次数、钱包余额、序号、手续费和总量。

## 节点参数

节点使用 `--test-funding /path/test-funding.json`，或者在 YAML 配置中填写 `test_funding: /path/test-funding.json`。文件格式：

```json
{
  "enabled": true,
  "chain_id": "原创世摘要的64位十六进制字符串",
  "start_height": 10403,
  "interval_blocks": 160,
  "amount": 1000000000,
  "accounts": ["测试钱包公钥的64位十六进制字符串"]
}
```

`start_height` 必须晚于已有链头。账户列表仅包含公钥，私钥由交易生成程序另行保存。节点将规则写入数据库，重启会自动加载；启动参数与已保存规则冲突时拒绝启动。恢复未启用过该规则的原始快照并省略开关，即可运行原规则的测试。

## 执行规则

设首发高度为 S，间隔为 I，当前高度为 h。发放次数为：

```
N(h) = 0                         h < S
N(h) = floor((h - S) / I) + 1     h >= S
```

每次给列表内每个账户增加 A，账户 nonce 不变。余额在该区块交易执行结束后增加，从下一块起可使用。发放和交易状态在同一个数据库批次中提交；分叉回滚和重放同时回退和恢复余额。

全部原生及合约余额之和，加上累计销毁费用，等于创世总量加 `N(h) × A × 账户数`。所有算术检查溢出。发放不计入 TPS 的交易数。

网络握手比较原链 ID 和发放配置的哈希，配置不同的节点不会互相同步。VDF 输入继续使用原创世摘要。统计增加 `test_funding_enabled`、`test_funding_issued`、`network_chain_id`；账户核对接口返回规则和累计发放次数。

## 验证记录

2026-12-02，WSL Ubuntu Release 构建：原有十一项账户与网络 CTest，加上 `TestFundingCorrectness`、`TestFundingNetwork`，共 13 项通过；Ansible 的 237 项 Python 测试通过。新增检查覆盖旧链启用、有效签名转账、周期发放、竞争区块、重组、重启、总量核对和配置不一致时的连接处理。本次未部署云端或运行百节点 TPS。
