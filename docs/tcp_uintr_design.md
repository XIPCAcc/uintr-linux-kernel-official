# TCP 数据就绪 UINTR 通知 — 设计文档

> 目标:TCP 收包路径在"数据就绪"时,除传统 epoll 唤醒外,可选地向接收者直接投递用户态中断(UINTR),实现零系统调用、零调度的就绪通知。本文给出修改点、语义约定与验证方案。

## 1. 背景与动机

当前 epoll 模式下,数据就绪到用户代码执行的完整链路:

```
softirq: tcp_queue_rcv(skb 入 receive_queue)
      → sk_data_ready = sock_def_readable            (net/core/sock.c:3214)
      → wake_up_interruptible_sync_poll(sk_wq)       (kernel/sched/wait.c:80/124)
      → ep_poll_callback                             (fs/eventpoll.c:1134)
      → epi 挂 rdllist + wake_up(ep->wq)
      → 调度器切换 → epoll_wait 系统调用返回          (fs/eventpoll.c:1782)
      → 用户态 recvmsg 系统调用
```

延迟开销:一次 wakeup 唤醒 + 调度延迟 + 两次系统调用边界。UINTR 旁路后:

```
softirq: tcp_queue_rcv → sock_def_readable
      → uintr_notify(): 置 UPID.puir 位 + ON 位 0→1 时发 IPI
      → 硬件 UIPI 直接打断目标 CPU 上运行的接收线程
      → 用户态 UINTR handler 第一条指令即可 recvmsg
```

**本质差异(必须明确)**:UINTR 是"向正在运行的线程投递事件",**不能唤醒睡眠中的任务**。若接收线程阻塞在 epoll_wait/schedule,通知仅在 UPID 中置位,待其恢复运行才被硬件投递。因此典型部署是:接收线程绑核常驻运行(自旋/busy-poll),或 UINTR + epoll 双通道并用。UINTR 换取的是"运行中线程的事件延迟从微秒级调度路径降到百纳秒级硬件投递"。

## 2. 内核现有能力(本树已具备,无需重造)

| 机制 | 位置 | 说明 |
|---|---|---|
| `uintr_notify_receiver(uvec, upid_ctx)` | arch/x86/kernel/uintr.c:1148 | 置 `UPID.puir` 对应位;`test_and_set(ON)` 仅在 0→1 时 `apic->send_UINTR`。**天然事件合并**,仅原子位操作,无锁,softirq 安全 |
| `uintr_notify(struct file *uvec_f)` | uintr.c:1191,已 EXPORT_SYMBOL_GPL | 面向 uvecfd 的通知入口 |
| `uintr_kern_notify(task)` | uintr.c:1218 | 无 fd 版本,取 receiver 最低注册向量;TTY ISIG 路径使用,atomic 安全 |
| `uvecfd_fget(fd)` | uintr.c:1253,已 EXPORT_SYMBOL_GPL | 校验 fd 是 uvecfd 并取 file 引用 |
| io_uring 先例 | io_uring/io_uring.c:2405-2437(注册)、540-543(CQ 就绪时 notify) | 与本设计同构:`uvecfd_fget` 存指针,事件点调 `uintr_notify` |
| TTY ISIG 先例 | kernel/signal.c:1470-1504、drivers/tty/n_tty.c:1083-1087 | sysctl `kernel.uintr_isig_mode` 切换 signal/UINTR 投递 |
| 用户态 API | `uintr_register_handler()` + `uintr_create_fd(uvector)` | receiver 注册 handler 并产出 uvec fd |

## 3. 方案选型

| 方案 | 描述 | 结论 |
|---|---|---|
| A. per-socket setsockopt | 新增 `SO_UINTR_UVEC`,socket 绑定一个 uvec fd,就绪时内核代发 | **采用**。粒度精确、opt-in、与 io_uring 注册模型一致、改动最小 |
| B. epoll 集成(如 EPOLLUINTR) | 在 ep_poll_callback 里向 epoll 实例绑定的 uvec 发中断 | 备选后续项。ep_poll_callback 在 ep->lock 读侧、软中断高频路径,侵入 epoll 核心风险高 |
| C. 全局 sysctl(仿 uintr_isig_mode) | 系统级开关 | 拒绝。粒度太粗,且 TCP 需要的是 per-socket 目标(uvec),不是全局模式位 |

发送端方式:`uintr_notify(uvec_f)`(per-socket 精确投递,内核作为 sender 向 receiver UPID 发 posted interrupt)。`uintr_kern_notify(task)` 面向进程组广播,不适合 socket 语义,不采用。

## 4. 详细设计

### 4.1 数据结构与 UAPI

`include/uapi/asm-generic/socket.h`(当前最大 `SO_RCVMARK 75`):

```c
#define SO_UINTR_UVEC	76	/* int uvec_fd, or -1 to detach */
```

`include/net/sock.h`(`struct sock`,与 sk_filter 等指针字段相邻):

```c
#ifdef CONFIG_X86_USER_INTERRUPTS
	struct file __rcu *sk_uvec_f;	/* UINTR notify target (uvecfd file) */
#endif
```

生命周期模型完全套用 io_uring 的 `ctx->cq_uintr_f`:
- **写方**(进程上下文,setsockopt):`uvecfd_fget()` 取引用 → 指针发布;
- **读方**(softirq,`sock_def_readable`):该函数本就持有 `rcu_read_lock`,直接 `rcu_dereference`,无额外同步;
- **释放**:`__sk_destruct()`(net/core/sock.c:2062,进程上下文且已在 RCU grace 之后)`fput`;运行期注销时 `xchg` 取旧值,`synchronize_rcu()` 后 `fput`。

### 4.2 注册/注销:setsockopt

`net/core/sock.c` 的 `sock_setsockopt` 新增分支(需 `lock_sock` 保证并发 set 的串行化):

```
case SO_UINTR_UVEC:
	val < 0  → 注销:old = xchg(&sk->sk_uvec_f, NULL);等 grace 后 fput(old)
	val >= 0 → new = uvecfd_fget(val)  (失败直接返回错误,不影响旧注册)
	           old = xchg(&sk->sk_uvec_f, new);等 grace 后 fput(old)
```

`sock_getsockopt` 对应返回当前绑定的 uvec fd(可在注册时把 fd 存进 sk 或者只返回 bool,取实现简单者)。`sock_init_data()` 中初始化为 NULL。

> 安全说明:与 io_uring 相同,内核不校验 uvec fd 的属主与 socket 属主是否一致。跨进程使用时由用户态经 SCM_RIGHTS/pidfd_getfd 传递 uvec fd。若需要收紧,可加"sender 必须与 uvecfd 打开者同 credential"检查,列为开放问题。

### 4.3 通知点:sock_def_readable(核心修改)

`net/core/sock.c:3214`:

```c
void sock_def_readable(struct sock *sk)
{
	struct socket_wq *wq;

	rcu_read_lock();
	wq = rcu_dereference(sk->sk_wq);
	if (skwq_has_sleeper(wq))
		wake_up_interruptible_sync_poll(&wq->wait, EPOLLIN | EPOLLPRI |
						EPOLLRDNORM | EPOLLRDBAND);
#ifdef CONFIG_X86_USER_INTERRUPTS
	{
		struct file *f = rcu_dereference(sk->sk_uvec_f);

		if (f)
			uintr_notify(f);
	}
#endif
	sk_wake_async(sk, SOCK_WAKE_WAITD, POLL_IN);
	rcu_read_unlock();
}
```

**为什么选这里**:
1. 它是所有协议族"读就绪"的汇聚点,一处修改 TCP/UDP/UNIX 全部生效;
2. TCP 特有的就绪门槛(`tcp_data_ready` 的 `tcp_epollin_ready(sk, sk_rcvlowat) || SOCK_DONE` 检查,net/ipv4/tcp_input.c:5001)位于其**上游**,rcvlowat、EOF 语义天然继承;
3. 数据已由 `tcp_queue_rcv` 入队(先入队后通知),handler 里 `recvmsg` 不会读到空队列;
4. `wake_up` 原路径完全保留——UINTR 是旁路而非替换,epoll 兜底语义不变,也便于 A/B 测量。

**若只想要 TCP 生效**(备选):把通知挪到 `tcp_data_ready()`(tcp_input.c:5001)尾部,门槛判断之后。代价是每个协议族都要各改一处,不推荐作为第一版。

### 4.4 语义约定

1. **软中断安全**:`uintr_notify` 路径无锁(纯原子位操作 + APIC 编程),读方持 `rcu_read_lock`,file 引用由写方保证 grace period。
2. **事件合并**:同一 receiver 短时间多次就绪,UPID `ON` 位保证只发一次 IPI,`puir` 位累积;handler 被打断后循环读空 receive_queue 即可,无需 per-skb 一次中断。
3. **投递时机**:接收线程必须处于运行态(含用户态运行)才会收到;睡眠任务只在恢复运行后收到积压的合并通知。文档与 selftest 需显著标注。
4. **与 epoll/信号共存**:`wake_up`、SIGIO(`sk_wake_async`)均不动;三者可同时启用,由应用决定消费方式。
5. **风暴控制(可选优化,首版不做)**:仅当 `sk_receive_queue` 从空变非空时通知,或加每-socket hrtimer 限频。首版依赖 ON 位合并,先测数据再定。
6. **handler 侧约定**:vector 不区分来源;handler 内应一次性 `recvmsg` 到 EAGAIN,兼顾 ET 语义。

### 4.5 修改点清单

| # | 文件 | 位置 | 改动 |
|---|---|---|---|
| 1 | include/uapi/asm-generic/socket.h | 尾部 | `#define SO_UINTR_UVEC 76` |
| 2 | include/net/sock.h | `struct sock` | 新增 `sk_uvec_f`(CONFIG 保护) |
| 3 | net/core/sock.c | `sock_def_readable`(3214) | RCU 取 `sk_uvec_f`,`uintr_notify(f)` |
| 4 | net/core/sock.c | `sock_setsockopt` / `sock_getsockopt` | `SO_UINTR_UVEC` 注册/注销/查询 |
| 5 | net/core/sock.c | `sock_init_data` / `__sk_destruct`(2062) | 初始化 NULL / 兜底 `fput` |
| 6 | tools/testing/selftests/uintr/ | 新增 `tcp_uintr.c`、`tcp_uintr_latency.c`,改 Makefile | 功能与延迟自测 |
| — | arch/x86/kernel/uintr.c | — | **无需修改**,`uintr_notify`/`uvecfd_fget` 已 EXPORT |
| — | fs/eventpoll.c、include/linux | — | **无需修改**,epoll 路径保持原样 |

### 4.6 自测示例(伪代码,单进程即可)

```c
/* receiver 侧 */
uintr_register_handler(handler, 0);
uvec_fd = uintr_create_fd(VECTOR, 0);

sock = socket(AF_INET, SOCK_STREAM, 0);
setsockopt(sock, SOL_SOCKET, SO_UINTR_UVEC, &uvec_fd, sizeof(uvec_fd));
bind/listen/accept;      /* 与 peer 建立 TCP 连接 */

/* peer 写入数据 → handler 直接执行,零系统调用延迟 */
void handler(void) {     /* 用户态,硬件直接进入 */
	recv(sock, buf, sizeof(buf), MSG_DONTWAIT);   /* 循环读到 EAGAIN */
}

/* 注销 */
setsockopt(sock, SOL_SOCKET, SO_UINTR_UVEC, &(int){-1}, sizeof(int));
```

### 4.7 测量方案(复用 tty_isig_latency.c 思路)

- **t0**:`sock_def_readable` 入口(bpf tracepoint 或内核内 `ktime_get_ns` 打点导出);
- **t1(UINTR 路径)**:handler 首条指令处用户态 `rdtsc`;
- **t1(epoll 基线)**:同一 t0,epoll_wait 返回后用户态首条指令 `rdtsc`;
- 报告 min/avg/p99;对照组:同 socket 关闭 `SO_UINTR_UVEC`,接收线程阻塞在 epoll_wait。
- 预期:UINTR 路径省去调度唤醒 + 2 次系统调用边界,尾延迟应显著低于 epoll 基线(需实测验证,受 CPU 频率/IPI 距离影响)。

## 5. 风险与开放问题

1. **UPID 读改写竞态**:`uintr_notify_receiver` 自带 TODO(uintr.c:1163)——`puir` 置位与 `ON` 判断非原子 cmpxchg,理论上有丢 IPI 窗口(置位后由后续通知或线程返回时补偿)。沿用现状,不做前置依赖。
2. **receiver 先退出**:uvec fd 被 socket 持引用,file/upid_ctx 不释放,向"已不运行"的 UPID 置位无害(待其运行时投递);socket 关闭时统一 `fput`。
3. **注销路径的 `synchronize_rcu()`**:会阻塞 setsockopt 数毫秒;若不可接受,可换 `call_rcu` 包装,首版取简单实现。
4. **高 pps 下的 IPI 合并率**:ON 位合并效果需要实测;若 handler 处理能力跟不上 pps,考虑 4.4.5 的限频优化。
5. **安全边界**:uvec fd 与 socket 属主无绑定校验(与 io_uring 一致);如需收紧再讨论 credential 检查。
