# 一台 Linux 主机部署与比较 VDF

`scripts/vdf_batch_benchmark.py` 只编译 `Crypto/VDF.cpp`、chiavdf 运算依赖和独立基准，使用 GCC、CMake、GMP、libsodium、nlohmann JSON。默认 `T=65536`、100 轮、每项验证重复五次，在同一进程中比较旧版独立证明、共同类群独立证明、每八轮一份聚合证明。正确性检查通过后开始测速。

先在本机准备源码包。`--source-commit` 固定密码模块和基准源码，便于节点集成继续修改时保留同一份对照实现；部署脚本取当前工作树并逐文件记录 SHA-256。

```bash
python3 -B ansible/scripts/vdf_batch_benchmark.py prepare \
  --repo /absolute/path/Chain --source-commit 3278685 \
  --output /absolute/path/vdf-prepared-001
```

输出为 `source.tar.gz` 与 `package.json`，不包含主机清单或身份文件。传输复用现有 SSH/SFTP 或 Ansible 连接。

## Ansible 一键执行

将目标主机放入已有 inventory 的 `vdf_benchmark` 组，该组只选一台。沿用已有连接配置或 Ansible 密码输入。参数文件只存公开路径与构建参数：

```json
{
  "vdf_batch_archive": "/absolute/path/vdf-prepared-001/source.tar.gz",
  "vdf_batch_sha256": "填写 package.json 的 sha256",
  "vdf_batch_run_id": "fixed-001",
  "vdf_batch_root": "/opt/chain-work-batch-20261129",
  "vdf_batch_results": "/absolute/path/results",
  "vdf_batch_cc": "/opt/rh/gcc-toolset-13/root/usr/bin/gcc",
  "vdf_batch_cxx": "/opt/rh/gcc-toolset-13/root/usr/bin/g++"
}
```

```bash
ansible-playbook -i existing-inventory.yml ansible/vdf_batch_benchmark.yml \
  -e @vdf-benchmark-parameters.json
```

默认从允许使用的 CPU 中选两个不同核心；可用 `vdf_batch_cpus: "0,2"` 指定，先查看目标机 `lscpu -e=CPU,CORE,SOCKET`。同次对照的 A/B/C 使用相同 CPU 和两个验证线程。需要额外运行库时设置 `vdf_batch_library_path`。

## 通过现有 SSH 执行

把源码包和 `vdf_batch_benchmark.py`、`vdf_build.py`、`stage_release.py` 三个脚本上传；三个脚本放在同一个 `tools` 目录。目标机执行：

```bash
P=/usr/bin/python3
W=/opt/chain-work-batch-20261129

"$P" -B "$W/tools/vdf_batch_benchmark.py" run \
  --archive "$W/source.tar.gz" --archive-sha256 填写SHA256 \
  --root "$W/runs" --run-id fixed-001 \
  --cc /opt/rh/gcc-toolset-13/root/usr/bin/gcc \
  --cxx /opt/rh/gcc-toolset-13/root/usr/bin/g++

"$P" -B "$W/tools/vdf_batch_benchmark.py" status \
  --root "$W/runs" --run-id fixed-001

"$P" -B "$W/tools/vdf_batch_benchmark.py" collect \
  --root "$W/runs" --run-id fixed-001 --output "$W/fixed-001.tar.gz"
```

`run` 在前台执行，可由已有 SSH 后台任务或 Ansible async 启动。缺少系统默认头文件或库时，重复传入 `--include-dir`、`--library-dir`，运行库用 `--library-path`。参数也可通过 `--iterations`、`--rounds`、`--verify-repeats` 调整。

每个运行名对应独立目录。重复同一请求只返回已有状态，不重新计算；参数改变或失败后重试时使用新的运行名。`prepare` 和 `collect` 的目标文件已存在时退出，保留原结果。源码、编译结果和日志均不自动删除。

`results/benchmark.json` 保存逐轮数据、12 份组证明、生成平均时间与 A/B/C 相同32轮的验证对比。`results/self-test.json` 保存正确性结果；`machine.json`、`source-manifest.json`、`request.json`、`completed.json` 和 `logs/` 保存硬件、编译器、哈希、参数及全过程日志。`collect` 打包这些证据，排除构建中间文件。

源码打包、状态和收集的离线回归：

```bash
python3 -B -m unittest discover -s ansible/tests -p test_vdf_batch_benchmark.py -v
```

算法计时字段见 [独立基准说明](../Test/WorkBatchVdfBenchmark.md)。这一入口不启动区块链节点。
