# C89 daemon 测试缺口矩阵（任务 A）

方法：只读源码与测试，不用 gcov/lcov/插桩。
范围：`crates/remote-exec-daemon-c89/src/**`（约 35k 行）与 `tests/**`。
说明：本文档只记录缺口与计划，不记录进度或验证结果。

## P0（协议安全 / 错误路径 / 资源边界）

### core / source / config

- `rex_config_load`：数值键为 0、带引号值和 511 字节 EOF 无换行边界由共享 `core` suite
  覆盖；`ferror`/`fclose` 失败由仅测试构建的 stdio hook 覆盖。
- `rex_core_self_test`：fake 跳过、source/spawn/wait 失败、超时、缺 marker/EOF/exit、非零退出。

### net / port / stop

- `accept`/`recv` 真超时和 `send_partial` 背压/`wait_writable` 真超时由共享 `net` suite 覆盖；
  `SO_ERROR` 非零与查询失败由同 suite 注入覆盖。POSIX 与 OS/2 的异步 stop 触发方式分别见
  B2/B4.5。
- `rex_net_set_nonblocking` 成功和注入失败；重复监听同一地址/端口触发 bind 错误；注入 listen
  和 `getsockname` 失败并检查清理；NULL/空 listen host 的 wildcard 语义；invalid IPv4；
  `rex_net_close(NULL)`。
- POSIX spawn 的 pipe/fork/pthread 失败、stop/EINTR 组合。
- OS/2 相关项见 B4.5。

### yamux

- `ensure_frames`/`ensure_pending`/frame body NOMEM。
- `consume_stream` recv-window 极端状态。
- `queue_pending_update` delta overflow。

### wire / generated

- C89 生成 codec 全类型 round-trip、畸形、未知字段、missing/duplicate（见 B5）。
- 生成 codec reachability audit：未发现死类型；检查由 B5 的 xtask 单测维护。

### runtime / transfer / fs / main

- exec 拒绝矩阵见 B4.5。
- 更深 transfer import/export 状态机。
- OS/2 `fs_os2`/`encoding_os2` 见 B4.5。

## P1（功能边界 / 故障注入）

- block/buf：NULL/0/overflow/NOMEM；log flush 字段顺序/截断。
- net：`rex_net_set_nonblocking` 成功和注入失败；listen bind/listen/getsockname 失败；
  各公开 API 的 NULL/零长度参数；invalid IPv4；`rex_net_close(NULL)`。
- port：stdin closed/full、writer 失败、`rex_proc_finish_output`、spawn timeout、
  wait/release/pipe 边界。
- yamux：config 归一化（initial_window/max_frame_data/max_streams 0 或超限）、
  stream id 耗尽。
- runtime：interrupt 文本大小写/长度 2/6/0、content_bytes mismatch、超 8 字节；
  export 深度/symlink cycle/opendir/readdir/realpath 失败；import 状态机违规；
  liveness ping AGAIN/missed_pongs/wrap；retention TTL 等值/expiry；
  direct candidate 失败/超时。
- transfer：mode restore 警告、目录 mode >16、plan/terminal reserve/envelope cap/
  max_path_bytes 边界、ensure-dir/remove-tree 失败、UNSENDABLE/expire/touch/free 契约。
- fs：`rex_fs_opendir/readdir/close_dir` 错误注入、`rmdir/symlink` 直接错误。
- OS/2 相关项见 B4.5。

## P2（死代码 / 可访问性）

- Fake backend 的 spawn/stdin/self-path/time/spawn-helper 与 NULL finish/release stubs 由共享 `core`
  覆盖；POSIX daemon CLI 的 `--spawn-helper` stub 由 `main` suite 覆盖。Runner 自身的
  `--spawn-helper` 分发仍需独立验证。

## 测不了 / 需确认

- 真实硬件/内核故障。
- 每个 `malloc` 点的真实 OOM（只能覆盖有 hook 的分配点）。
- OS/2 若无覆盖率插桩：只能功能全覆盖，不能给行/分支数字。
- 依赖真实调度的时序窗口（用 hook 覆盖可控部分，剩余标注）。
- 需要外部网络/特权/真实 broker 的场景（用 peer 模拟）。
- OS/2 encoding fallback、symlink/readlink/chmod 的平台语义见 B4.5。

## 任务 B：批次计划

| 批次 | 主题 | 平台 |
|---|---|---|
| B1 | 协议安全：yamux 非法帧/窗口/flag + wire TLV 畸形 | POSIX + OS/2 |
| B2 | 错误路径：source/net/port/stop | POSIX + OS/2 |
| B3 | 故障注入：allocator / net EINTR+stop / fs | POSIX + OS/2 |
| B4 | runtime/transfer 校验 | POSIX + OS/2 |
| B4.5 | OS/2 tier0 对等：port/fs/encoding/errors/APIRET/signal/net/exec/self-test | POSIX + OS/2 |
| B5 | 生成 codec 全量 round-trip/畸形/`_size` 一致性 + 死类型取舍 | POSIX + OS/2 |
| B6 | CLI/retention/backoff/direct/transfer 深水区 | POSIX + OS/2 |

### B1：协议安全

范围：`tests/test_yamux.c`、`tests/test_wire.c`。
原则：只加测试；若某个分支没有可观察入口，先记录并移到故障注入，不在 B1 改生产代码。

#### B1.1 yamux 用例

1. `test_invalid_header_streaming`
   - bad version、bad type、DATA `length > max_frame_data`。
   - 走 `rex_yamux_input_reserve/commit`，断言 `REX_ERR_INVALID`、`rex_yamux_failed`、
     `next_event` 交付 ERROR、输出被丢弃。
2. `test_receive_window_exceeded`
   - `initial_window=2`，发 DATA `length=3`，断言 connection_fail。
3. `test_window_update_overflow`
   - `initial_window=0xFFFFFFFF`，再发 WINDOW_UPDATE `length=1`，断言 send window overflow。
4. `test_frame_flag_combinations`
   - DATA after FIN、重复 SYN、错误 parity/零 peer id、DATA|FIN 带 payload、
     DATA|RST 带 payload、WINDOW_UPDATE|FIN、WINDOW_UPDATE|RST、PING 无 SYN/ACK。
   - 每个用例断言事件顺序、stream 移除、失败时的 ERROR。
5. `test_input_api_errors`
   - reserve NULL、commit NULL、commit 超 header、commit 超 payload、split header、
     partial payload、`input_blocked` 后 commit、failed 后 commit。
6. `test_terminal_error_synthesis`
   - 事件环满时触发 connection_fail，断言已排队事件先交付、ERROR 仍可观察。
7. `test_frame_pending_compaction`
   - 队列 >8 个控制帧，消费部分后再入队，断言顺序与 `queued_controls`/`transient_controls` 计数。
8. `test_output_api_errors`
   - `copy_output` NULL/0 容量、`consume_output` NULL/超额、`next_frame` 部分消费、
     `take_output` 部分消费、`frame_release(NULL)`、`discard_output(NULL)`。

不可达/需 hook 的分支：
- `consume_stream` recv-window overflow（正常 API 下 recv_window 不会接近上限）。
- `queue_pending_update` delta overflow（需要构造极端 pending 状态）。
- `ensure_frames`/`ensure_pending`/frame body NOMEM。

#### B1.2 wire 用例

1. `test_tlv_malformed`
   - field id 0、id > 0xFFFFFFFF、截断 id、截断 length、截断 payload、trailing bytes。
2. `test_uvarint_edges`
   - `rex_uvarint_decode` trailing bytes、`rex_uvarint_size` 边界、0/最大值。
3. `test_wire_scalar_edges`
   - 非法 UTF-8、空 string/blob、固定长度不匹配、i32/i64 最小/最大、f64 字节序。
4. `test_generated_nested_missing_duplicate`
   - 带嵌套 required 的类型（Hello、ExecOpen、ImportOpen 的 Root），删除/重复嵌套字段，
     断言 `REX_ERR_INVALID`。
5. `test_generated_unknown_field`
   - 每个 generated record 加未知 field id；普通 struct 接受未知字段，tagged oneof 拒绝未知
     variant/额外字段。代表性嵌套 record 单独断言递归行为。`InstanceId` 和非 tagged enum
     是标量编码，没有 TLV 字段可供忽略。
6. `test_envelope_encode_limits`
   - body 超限、kind 超限、message limit。
7. `test_generated_size_write_agreement`
   - 代表性类型（含 vector/optional）`_size` 与 `_write` 长度一致。
8. `test_contract_lookup_edges`
   - `rex_error_kind_name` 越界、`rex_error_spec_by_wire(NULL/unknown)`、
     `rex_message_kind_name`、`rex_message_since_minor`、unknown fallback。

#### B1 验收

- `make test-yamux`、`make test-wire` 全绿。
- POSIX `make test` 全绿。
- OS/2 `run-tests.exe`：`yamux`、`wire` 全绿。
- `scripts/clang_format.sh check`。
- yamux/wire 单测用 ASan+UBSan 跑一遍（POSIX；OS/2 不支持该 sanitizer 流程）。
- 不改生产代码；必须加 hook 时单独列出并最小化，且 POSIX/OS2 都编译通过。

#### B1 退出标准

- 上述用例全部实现并通过。
- 每个用例在 POSIX 和 OS/2 都执行。
- 未覆盖分支要么有明确 hook 计划，要么记录为“测不了”。
- 不引入 flaky 时序依赖。

### B2：错误路径

- net stop/EINTR：connect/accept/recv/wait_writable 的 `REX_ERR_INTERRUPTED`，
  用 SIGALRM 验证 POSIX 真实 EINTR。
- POSIX stop：SIGINT、SIGCHLD、真实 loop open 不重置、SIGTERM/SIGINT 各一次 fork 中断。
- OS/2 相关项见 B4.5。

### B3：故障注入

- allocator hook：buf/block/source。
- POSIX net EINTR/stop hook。
- POSIX spawn timeout。
- fs 错误：missing/exists/not-directory/非空 rmdir/symlink/readlink/permission denied/stat kind。
- OS/2 相关项见 B4.5。

### B4：runtime/transfer 校验

- reverse 握手拒绝：bad magic/major、空/未授权/超长 broker id、unexpected control、
  peer ERROR、activation id 不匹配、stale candidate。
- exec 控制拒绝：session closing/exited、malformed ExecOpen/Stop/Release/WriteStart、
  unknown open kind、spawn timeout/internal。
- transfer open 校验：compression unsupported、root 数/重名/overlap、relative/too-long/
  invalid UTF-8、EXACT 多 root、MULTIPLE kind。
- 路径硬化：空/`.`/`..`/embedded slash、>255、OS/2 尾点/尾空格、
  CON/PRN/AUX/NUL/COM1-9/LPT1-9、symlink 父目录穿越。
- OS/2 runtime/transfer/self-test 的对等项见 B4.5。

### B4.5：OS/2 tier0 对等

目标：POSIX 有的 host-agnostic 行为套件，OS/2 必须执行同一套断言；只有明确平台语义不同的触发器或不支持的功能才允许分支/跳过。
判定标准：功能实现以 OS/2 跑通为准；POSIX 通过不算数。

#### 1. `os2-port` 单元套件

- `rex_stop_install/reset/request/requested`。
- owner-thread guard：`rex_loop_*` 与 `rex_spawn*`，共用 `test_port_shared.c`。
- `test_port_shared.c` 在 POSIX/OS/2 两端共用 capture close/exit、source failure notice、
  `rex_source_write_text` 等待字符空间、capture space wakeup、detached stdin release。
- `rex_loop_open`/`wait_event`/`poll_event`/`wake`；`DosCreateEventSem` 失败。
- `rex_spawner` mutex 失败；同步原语的 `DosCreateMutexSem` / `DosCreateEventSem` 初始化失败通过
  `os2-port` APIRET failpoint 覆盖。
- spawn timeout、watchdog 超时、进程树清理。
- `DosWaitThread`/`DosWaitEventSem`/`DosWaitChild` 边界。
- `reap_pid` 的 `DosWaitChild` 需要重试 `ERROR_INTERRUPT`（与 `port_os2.c:2048` 的重试行为不一致）。
- helper `read_exact`/`write_exact` 需要处理 `DosRead`/`DosWrite` 的 `ERROR_INTERRUPT`。

#### 2. filesystem contract（共享 `core` suite）

- POSIX/OS/2 共用基本 I/O、目录遍历、path resolve、native error domain 断言；覆盖不存在目录
  （失败可在 `opendir` 或首个 `readdir` 暴露）、过短名称缓冲区、EOF 与 invalid handle。
- `test_core.c` 的窄平台分支覆盖 symlink/readlink、chmod 语义和名称大小写规则。
- 超长名、路径转换故障仍待补。
- 保留名：CON/PRN/AUX/NUL/COM1-9/LPT1-9；LPT10/COM10 非保留。
- OS/2 尾点/尾空格/非法字符。

#### 3. `os2-encoding` 单元套件

- identity、ASCII 快路径。
- codepage 转换、fallback codepage 选择。
- 非法 UTF-8、截断 carry、flush。
- `used_fallback` 语义。
- pool/query/ensure_plan 失败路径。
- 确认 identity、UTF-8 fallback、codepage fallback 的预期语义。
- `encoding_os2.c` 不是 stub；缺的是系统性单元覆盖。

#### 4. native error boundaries（共享 `core` / `net` suites）

- 共享 `core` suite 对 POSIX errno 与 OS/2 APIRET 的 `reason_from_*` 全表做 host-agnostic
  表驱动断言；真实 filesystem 操作验证 native domain/code；`net` 覆盖无效参数与 NULL API 入参。
- 网络 `SO_ERROR` 非零、`getsockopt(SO_ERROR)` 查询失败和 `getsockname` 失败由共享 `net` suite
  注入覆盖；send 背压/writable timeout 由本机 peer 验证，重复绑定覆盖 bind/listen 失败清理，
  wildcard host 行为由 NULL/空 host 输入覆盖。
- `doserror` 只覆盖弹窗抑制，不覆盖错误映射。

#### 5. OS/2 异步 signal / interrupt

- 辅助线程 `raise(SIGTERM)`/`raise(SIGINT)`。
- 主线程阻塞在 `rex_loop_wait_event`、accept、recv、send。
- 断言 `REX_ERR_INTERRUPTED` / `REX_STOP_SIGNAL`。
- `send_partial`/`send_all` 的 EINTR 重试使用两端相同的单次注入 hook 和断言；stop 到达后中断
  发送需要真实阻塞窗口或可控 hook。
- signal 到达 `DosWaitEventSem`/`DosWaitChild`/`DosRead`/`DosWrite` 时的行为。
- `stop --stop-self` 只做同步 raise，不算阻塞中断覆盖。

#### 6. OS/2 net 细节

- accept/recv 真超时。
- send 成功、nonblocking 背压、`send_partial`/`send_all` 和 `wait_writable` 成功/超时。
- `set_nonblocking` 成功/注入失败。
- `rex_net_close(NULL)`。
- `SO_ERROR` 非零和查询失败已由共享 `net` suite 覆盖。
- 重复 bind 失败、listen/`getsockname` 注入失败、invalid IPv4、NULL/空 wildcard host。
- 每个等待点都要有 stop/interrupt 用例。
- 阻塞 `send` 中途不可打断的限制需要测试或明确记录。

#### 7. 剩余 APIRET 故障注入

- `DosExecPgm`（helper + parent）。
- `DosCreateNPipe`。
- `DosRead`/`DosWrite`。
- `DosWaitChild`。
- `_beginthread`。
- 其余 `DosCreateEventSem`/`DosCreateMutexSem` 失败点。

#### 8. OS/2 self-test 失败分支

- fake 跳过。
- source/spawn/wait 失败。
- 超时。
- 缺 marker/EOF/exit。
- 非零退出。

#### 9. exec 拒绝矩阵

- session closing/exited。
- malformed `ExecOpen`/`ExecStop`/`ExecRelease`/`ExecWriteStart`。
- unknown open kind。
- spawn timeout/internal。
- activation id 不匹配、unexpected control、peer ERROR、stale candidate。
- B4 的“全部错误码”需要逐项用例支撑，不能只靠零散覆盖。

#### 10. manifest 与共享测试

- common suite 名称与 POSIX 对齐；POSIX/OS/2 的 port runner 都用逻辑名 `port`。仅保留有独立
  实现依据的 `doserror`、`os2-encoding` 平台专属 suite。
- loop/spawner 初始化故障由 `os2-port` 自身覆盖，不再通过 peer 的 `fault` 命令重复运行。
- 共享测试应共享行为断言；平台触发器可以不同：`test_net.c` 用相同 EINTR 注入断言验证两端
  send 重试，POSIX 的 SIGALRM 与 OS/2 的辅助线程分别触发 accept/recv stop。
- config/request shell 与 binary file output 在 peer suite 两端都执行；OS/2 用 CMD `type`，POSIX
  用 `cat`。POSIX config-shell wrapper 的 marker 有实际作用：若 daemon 忽略配置，它会退回
  `/bin/sh`，测试即可发现；request-shell 用例也用它断言请求覆盖 config。OS/2 没有可移植的
  第二个 shell，peer 启动 daemon 时将其子环境的 `COMSPEC` 设成不存在的命令，保留配置中的
  `cmd.exe`，这样 config-shell 用例能区分“使用配置”与“退回 COMSPEC”。触发方式按平台不同，
  shell 命令输出与退出状态断言共用；显式 request-shell 的优先级在两边都由 `bad shell` 的
  负向用例验证（若请求 shell 被忽略，配置 shell 会让命令成功）。
- raw high-byte 输出与 child environment 检查都在两端执行：输出统一断言 UTF-8 有效且 marker
  完整；子进程探针在 OS/2 断言 daemon 注入的 `C.UTF-8`，在 POSIX 断言继承 peer 的 locale
  值（含变量未设置的情况）。
- Invalid UTF-8 command 在两端都由 wire string decoder 拒绝为 `bad_request`；不再把 POSIX
  一侧跳过或误记为透传行为。
- Slash workdir 在 POSIX 与 OS/2 共用同一组结果断言：POSIX 接收原生斜线路径，OS/2 验证斜线
  路径归一化，不再把 POSIX 一侧列为 skip。
- symlink/ELOOP 与特殊文件是 POSIX 文件系统语义；OS/2 没有对应对象，必须由共享 suite
  显式 skip，不能为凑对等增加模拟的 OS/2 用例。
- 每个共享测试的 OS/2 路径必须实际执行，不能只编译。

#### 11. 验收

- POSIX `make test` 全绿。
- OS/2 `run-tests.exe` 全绿。
- 共用 `core` / `net` / `port` suites 在 POSIX 和 OS/2 都执行；仅 OS/2 的 encoding、DosError
  断言保留平台 gate。
- 所有 APIRET 钩子接入故障套件。
- 所有 OS/2 等待点有 stop/interrupt 用例。
- `clang_format.sh check` 通过。
- OS/2 无 ASan/UBSan；POSIX 侧仍需跑 ASan/UBSan。

### B5：生成 codec

- xtask 从 wire model 与 ID/TLV schema 自动生成 codec fixture 初始化和测试清单；共享 `wire` suite
  覆盖全部 91 个 codec 类型、97 个 round-trip case（含每个 tagged oneof 分支），并逐 case 检查
  `_size`/`_write` 一致性。新增或变更生成类型无需手写类型/分支清单。
- `xtask` 从 wire model 与 `id_tlv.toml` 生成 C89 record/字段测试清单；共享 suite 对全部 76 个
  TLV record 执行测试。当前 161 个 required TLV 字段逐个删除并断言 decode 失败；编码 fixture
  实际包含的每个 active known field 逐个重复并断言 decode 失败。unknown field 按 generated
  类型策略断言：普通 struct 忽略，tagged oneof 拒绝。`InstanceId` 是固定 16-byte newtype，不
  属于 TLV record，仍由独立边界测试覆盖。
- 所有生成类型及 oneof 分支都有截断/非法输入检查；嵌套 required、duplicate 与 unknown
  传播仍由代表性 nested record 用例覆盖。
- 原计划提到“25 个死类型”，但 reachability audit 未发现死类型：91 个 C89 decoder 均可从
  52 个 contract message payload（含 Hello/Welcome bootstrap）递归到达；另有
  `ReverseRegistration`/`ReverseRegistrationAck` 两种 bootstrap handshake payload。
  `xtask` 新增 reachability 单测，后续新增孤立 codec 会使检查失败。

### B6：CLI / retention / 深水区

- daemon 与 runner 的 `--spawn-helper` 分发边界；runner 无显式配置时的 `--self-test` 默认配置路径。
- shared filesystem resolve 输出缓冲过短返回 `NAME_TOO_LONG`，POSIX/OS/2 共用断言。
- retention/drain/TTL 等值与过期、direct candidate handshake timeout/peer-close failure；
  candidate setup failure 仍待补。handshake timeout 用 fake clock 检查 deadline 前保留 candidate、
  等值 deadline 清理 candidate 且 active link 不变；peer-close failure 检查只清理 candidate，
  active link 保持不变。
- backoff 0/低值、饱和阈值前一格/阈值、最大值前一格/最大值。
- import/export 深状态机。
- fs 超长名与路径转换边界。

## 剩余缺口（B4.5 后）

### 信号 / 中断

- 真实异步 `DosSendSignalException` 投递未进入测试套件：
  - target 安装 CRT `signal`、focus 设置成功（`focus_rc=0`）；
  - 独立 sender 子进程发送 `XCPT_SIGNAL_INTR` 仍返回 `ERROR_NO_SIGNAL_SENT`（205）；
  - 当前 headless 远程会话无法取得可用的 Vio signal focus，测试只保留跳过分支。
- stop-before-call 覆盖发送前已设置 stop 的边界；单次阻塞 `send` 中途无法打断，受后端 API
  限制，未覆盖。
- `DosRead` 注入未覆盖：hook 位于 helper 的 `read_exact`，子进程不继承父进程测试标志，父侧无法触发。
- `DosWaitChild` 注入只经 watchdog 失败清理间接触发，未单独断言重试/错误路径。

### OS/2 对等

- socket 创建和 `setsockopt` 的 native syscall 故障注入仍待补；公开 API 参数、重复 bind、
  listen/getsockname/nonblocking 失败与 NULL/空 wildcard host 已有共享覆盖；`SO_ERROR` 非零与查询
  失败、send 背压/writable timeout 已有共享覆盖。encoding 也未覆盖完整 codepage 表。
- self-test 的 “EOF missing” 分支未覆盖。
- `test_net.c` 的 POSIX SIGALRM 和 OS/2 辅助线程提供不同的 accept/recv stop 触发器；send EINTR
  重试使用两端共用的注入测试。symlink/ELOOP 路径是 POSIX-only，OS/2 显式跳过，不需要独立模拟用例。

### 其他批次

- B5：生成 codec 全类型畸形、未知字段/missing/duplicate 覆盖；死类型项经 reachability audit
  证明不适用，所有生成 decoder 均有协议入口或 handshake 入口。
- B6：其余 main CLI 边界、retention/drain/TTL、direct candidate setup failure、
  import/export 深状态机、fs 超长名与路径转换边界。
