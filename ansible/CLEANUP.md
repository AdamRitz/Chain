# 清理旧实验文件

`cluster_cleanup.yml` 默认只审计。每台机器先保存目录清单，再根据该机器的审计结果删除。清单、文件 SHA256、进程引用和删除结果会保存到控制机，供后续 99 台机器复用。

## 开机后一次完成检查和清理

`cluster_ready.py` 用 32 个 Ansible 进程检查 SSH、清理清单中的旧文件、检查测试所需空间。各台服务器自动生成自己的审计文件；共用路径清单即可，无需逐台整理。已不存在的目录直接跳过，不扫描进程或读取文件内容。

在测试配置中增加：

```json
{
  "clock_inventory": "/absolute/inventory.json",
  "cleanup_plan": "/absolute/cleanup-plan.json",
  "cleanup_backup_record": "/absolute/cleanup-backup.json",
  "extra_vars_file": "/absolute/connection-env.json",
  "database_bytes_per_tx": 512
}
```

```bash
# 只检查连接和空间。
python3 -B ansible/scripts/cluster_ready.py check --config /absolute/test.json \
  --output /absolute/check-001 --duration 3600 --rate 10000

# 连接检查、自动审计、删除旧文件、空间检查。
python3 -B ansible/scripts/cluster_ready.py clean --config /absolute/test.json \
  --output /absolute/clean-001 --duration 3600 --rate 10000
```

结果目录每次使用新名称。`--limit node001` 只检查该主机。`summary.json` 列出连接失败、空间不足和清理失败的机器；全部通过才返回 0。调用方先执行该命令，成功后执行测试。检查过程不读取交易数据集、不编译程序，也不启动区块链节点。

空间要求为 `rate × (duration + 2) × database_bytes_per_tx + 1 GiB`，与当前一小时测试入口一致。`cleanup_plan_files` 和 `cleanup_backup_record_files` 可按主机覆盖清单、备份记录；通用备份仅用于已有共同程序包的旧程序文件。各台独有的数据库、日志和结果需要分别保存。

## 清单

清单使用绝对路径，逐项列出目标，不展开通配符。`managed_roots` 可以包含多个 `/opt/chain-*` 或 `/opt/fisco-*` 根目录。其他机器没有某个旧目录时，会记录 `already_absent`。

```json
{
  "schema": 1,
  "managed_roots": ["/opt/chain-vdf", "/opt/chain-propagation"],
  "protected": [
    "/opt/chain-work-group16-3000000-20261129",
    "/opt/chain-vdf/releases/vdf/work-group16-a0ca5a8",
    "/opt/chain-vdf/releases/vdf/continuous32-001",
    "/opt/chain-vdf/setup/venv",
    "/opt/chain-hundred-20261125/runtime-libraries"
  ],
  "backup_complete": true,
  "backup_record": "/opt/chain-vdf/checks/evidence/cleanup-backup.json",
  "paths": [
    {"path": "/opt/chain-vdf/releases/vdf/old-version/build", "kind": "build"},
    {"path": "/opt/chain-vdf/releases/vdf/old-version/venv", "kind": "venv"},
    {"path": "/opt/chain-propagation/releases/old-version/bin", "kind": "old_release"}
  ]
}
```

`protected` 填当前源码、发布包、运行库、历史、Work 文件、数据集和部署脚本实际使用的文件。目标与保护路径重叠时整个清单检查失败。清单中的不同目标也不能存在父子关系。

支持的 `kind`：

| kind | 允许的路径 |
| --- | --- |
| `build` | 名为 `build` 的目录，或其直接子目录 `CMakeFiles` |
| `venv` | 名为 `venv` 的目录 |
| `test_db` | `test-data`、`tests`、`cases` 下名为 `db` 或 `database` 的目录 |
| `old_release` | `releases`、`controller`、`local-releases` 内旧版本的 `bin`、`lib` 子目录 |
| `package_cache` | 根目录直接包含的 `tools/packages`、`ansible-tools/packages`、`tools/vdf/packages`；内部只能是普通 `*.tar.gz` 文件 |

源码、history、work-cache、work-vdf、private、keys、dataset、results、reports、`.git`、`.ssh`、私钥文件和 `.seed` 文件会阻止删除。旧 release 只删除明确列出的 `bin` 和 `lib`，保留 source、manifest 和 build-proof。测试目录里若还含 Work 或身份数据，不能把整个测试目录加入清单。

目标目录及其祖先不能是符号链接。venv 内的 `bin/python`、`lib64` 等链接只记录链接文本，删除时只移除链接。清理包缓存前先保留需要的归档；当前发布包应放入 `protected`。

删除前由操作者保留需要的构建日志、程序包等，并生成 `backup_record`。该文件应列出备份位置和 SHA256；脚本检查 `backup_complete=true`，并要求备份记录与审计时的 SHA256 一致。默认审计不要求完成备份；若审计时尚未保留备份，应完成后重新审计。全部目标已经不存在时可直接返回成功。

## 单机命令

在 Linux 目标机以 root 执行，输出路径每次使用新文件名：

```bash
python3 -B cluster_cleanup.py audit --plan /var/tmp/plan.json --output /var/tmp/cleanup-audit-001.json
python3 -B cluster_cleanup.py apply --audit /var/tmp/cleanup-audit-001.json --output /var/tmp/cleanup-result-001.json
```

输入文件也使用绝对路径，例如 `--plan /var/tmp/plan.json`。审计记录实际路径、文件数、字节数、inode、时间、目录 SHA256，以及 `/proc` 的 `cmdline`、`exe`、`cwd`、`fd`、`maps` 引用。报告只记录 PID 和引用类型，不保存命令行内容。每个普通文件计算完整 SHA256，大目录需要相应磁盘读取时间。

审计和删除阶段各读取文件内容一次，以发现相同大小、相同时间戳的内容变化。执行删除前再次检查完整文件列表、inode、类型、大小、mtime 和 ctime，省去原来的第三次完整读取。进程引用每阶段统一扫描一次。旧审计文件没有元数据摘要时仍使用完整 SHA256 复核。结果包含 `removed`、`already_absent`、`skipped`、`failed` 和磁盘清理前后容量。`skipped` 或 `failed` 会返回非零退出码；其余已删除目录的结果仍会保存。删除后可用同一审计文件重复执行，输出改用新名称。

## Ansible 批量执行

从 `ansible` 目录执行。以下命令仅做语法检查，不连接节点：

```bash
ansible-playbook -i /absolute/inventory.ini cluster_cleanup.yml --syntax-check
```

把控制机变量保存为 `/absolute/cleanup-vars.json`：

```json
{
  "chain_cleanup_plan": "/absolute/cleanup-plan.json",
  "chain_cleanup_result_dir": "/absolute/cleanup-results",
  "chain_cleanup_backup_record_local": "/absolute/cleanup-backup.json"
}
```

`chain_cleanup_backup_record_local` 可省略。提供时，审计前会把已有备份记录复制到每台目标机清单中的 `backup_record` 路径。此操作复制的是记录文件；需要保存的构建证据和归档应提前备份。

```bash
# 第一步只审计，32 台并行。
ansible-playbook -i /absolute/inventory.ini cluster_cleanup.yml -f 32 \
  -e @/absolute/cleanup-vars.json -e chain_cleanup_run_id=audit-001

# 根据刚才各台机器保存的审计结果删除。
ansible-playbook -i /absolute/inventory.ini cluster_cleanup.yml -f 32 \
  -e @/absolute/cleanup-vars.json \
  -e chain_cleanup_action=apply -e chain_cleanup_audit_id=audit-001 \
  -e chain_cleanup_run_id=apply-001

# 已有明确清单和备份记录时，一次执行审计与清理。
ansible-playbook -i /absolute/inventory.ini cluster_cleanup.yml -f 32 \
  -e @/absolute/cleanup-vars.json -e chain_cleanup_action=run \
  -e chain_cleanup_run_id=clean-001
```

先在已开启的一台上使用 `--limit 主机名`。其余机器开启后再移除 `--limit`。每台机器保留独立审计，不能把一台的 inode 和文件摘要用于另一台。清单路径不同的机器可以通过以下变量选择各自的文件：

```json
{
  "chain_cleanup_plan_files": {
    "node001": "/absolute/plans/node001.json",
    "node002": "/absolute/plans/node002.json"
  }
}
```

目标机记录位于 `/var/tmp/chain-cleanup/<运行编号>/`。控制机记录位于 `chain_cleanup_result_dir/<主机名>/<运行编号>/`，包含 `audit.json`、`result.json` 和 `execution.json`。同时保留原始计划及备份记录，下一批复用路径清单、重新执行审计即可。

## 本地验证

```bash
PYTHONDONTWRITEBYTECODE=1 python3 -B -m unittest discover -s ansible/tests -p test_cluster_cleanup.py -v
```

测试只操作新建临时目录，覆盖危险路径、保护目录、进程引用、文件变化、正常 venv 链接、包缓存和重复执行。
