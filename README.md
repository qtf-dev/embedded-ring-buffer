# Portable Embedded Ring Buffer (C99)

一个轻量级、高性能、零外部依赖、高可移植性的通用环形缓冲区（Ring Buffer）C99 组件。专为裸机单片机（ARM Cortex-M / RISC-V / DSP）、RTOS（FreeRTOS / RT-Thread / Zephyr）以及桌面端（Linux / Windows / macOS）设计，代码统一采用 **Allman 风格**与 **UTF-8** 编码。

## 核心特性

- **100% 槽位利用率（无浪费槽位、无 2 的幂限制）**：采用**双倍镜像索引算法 `[0, 2 * capacity)`**，支持任意容量 `capacity >= 1`（如 `1`、`100`、`40960`、`1024`），并且热路径**完全消除 `%` 取模与 `/` 除法指令**。
- **字节流与任意结构体通吃**：既支持字节流（`elem_size == 1` 自动走单字节免 `memcpy` 快路径），也支持任意定长结构体（如 CAN 帧、传感采样数据包）。
- **高解耦并发模型**：
  - 默认 **Lock-Free 无锁 SPSC**（`lock_ops == NULL`），内置跨编译器 `Acquire / Release` 内存屏障（自动适配 C11 `<stdatomic.h>`、GCC / Clang / ARMClang、Keil ARMCC v5 `__dmb/__schedule_barrier`、IAR `__DMB`、MSVC）。
  - 支持**按实例依赖注入并发锁**（`rb_lock_ops_t`），携带 `uintptr_t key` 状态字，天然支持嵌套临界区安全，可无缝对接裸机中断开关、FreeRTOS、RT-Thread、POSIX 互斥锁。
- **DMA 零拷贝线性块接口**：提供 `rb_write_claim / commit` 与 `rb_read_claim / commit`，直接把环形缓冲的物理连续段交给 DMA 收发，彻底省掉中间暂存缓冲与额外拷贝。
- **原子整帧与协议解析原语**：`rb_push_exact / rb_pop_exact`（全写或全不写，杜绝截断半帧）、`rb_peek_at`（任意偏移偷看帧头）、`rb_skip`（零拷贝丢弃）。
- **高安全防线与可裁剪诊断**：严格拦截 `NULL`、乘法溢出与释放后误用；提供 `RB_INIT_ARRAY()` 编译期自动推导元素个数与大小；内置饱和溢出计数、峰值水位线与精确 `0..100%` 占用率统计，支持编译期零开销裁剪。

---

## 目录结构

```text
RingBuffer/
├── Inc/
│   └── ring_buffer.h          # 公开 API 头文件（唯一需要 include 的文件）
├── Src/
│   └── ring_buffer.c          # 纯 C99 核心实现（零外部依赖）
├── tests/
│   └── test_ring_buffer.c     # 独立 C99 单元测试套件
├── docs/
│   └── DEV_WORKFLOW_CN.md     # 嵌入式组件标准开发、测试与 GitHub 发布教程
├── .github/
│   └── workflows/ci.yml       # GitHub Actions 自动化编译与单元测试流水线
├── .clang-format              # Allman 代码风格格式化规则
├── .gitignore                 # Git 忽略规则
├── CHANGELOG.md               # 版本变更日志
├── CMakeLists.txt             # 跨平台构建与 CTest 集成脚本
├── LICENSE                    # MIT 开源协议
└── README.md                  # 本说明文档
```

---

## 快速上手

只需将 `Inc/ring_buffer.h` 与 `Src/ring_buffer.c` 这 **2 个文件**放入任意 C99/C11/C++ 工程即可直接使用。

### 1. 基础字节流（无锁 SPSC：中断生产 → 主循环消费）

```c
#include "ring_buffer.h"

static rb_t uart_rx_rb;
RB_DECLARE_STORAGE(uart_rx_mem, uint8_t, 512);

void uart_init(void)
{
    /* 自动推导容量=512，元素大小=sizeof(uint8_t) */
    RB_INIT_ARRAY(&uart_rx_rb, uart_rx_mem);
}

/* 生产者：例如串口接收中断（无需关中断） */
void uart_rx_isr(uint8_t byte)
{
    rb_push(&uart_rx_rb, &byte);
}

/* 消费者：主循环或后台任务 */
void uart_process(void)
{
    uint8_t buf[64];
    size_t n = rb_pop_batch(&uart_rx_rb, buf, sizeof(buf));
    if (n > 0U)
    {
        /* 处理 buf[0 .. n-1] */
    }
}
```

### 2. 零拷贝 DMA 发送（彻底消除中间暂存数组）

```c
static volatile size_t s_dma_tx_len = 0;

void uart_kick_dma_tx(rb_t *tx_rb)
{
    if (s_dma_tx_len > 0U)
    {
        return; /* DMA 正在发送中 */
    }

    const void *ptr = NULL;
    size_t len = rb_read_claim(tx_rb, &ptr);
    if (len > 0U)
    {
        s_dma_tx_len = len;
        /* 直接把 RingBuffer 内部物理连续地址交给 DMA，0 次额外拷贝 */
        HAL_UART_Transmit_DMA(&huart1, (uint8_t *)ptr, (uint16_t)len);
    }
}

/* DMA 发送完成中断回调 */
void HAL_UART_TxCpltCallback(UART_HandleTypeDef *huart)
{
    rb_read_commit(&tx_rb, s_dma_tx_len);
    s_dma_tx_len = 0U;
    uart_kick_dma_tx(&tx_rb); /* 若尾部回绕后仍有剩余数据，自动接续下一段 DMA */
}
```

### 3. 多平台并发锁适配（用于 MPSC / MPMC 或覆盖写模式）

#### 裸机 ARM Cortex-M（支持临界区嵌套安全）
```c
static uintptr_t cortex_m_irq_lock(void *ctx)
{
    (void)ctx;
    uintptr_t primask = (uintptr_t)__get_PRIMASK();
    __disable_irq();
    return primask;
}

static void cortex_m_irq_unlock(void *ctx, uintptr_t key)
{
    (void)ctx;
    __set_PRIMASK((uint32_t)key);
}

/* 无状态锁可直接存放在 Flash 中，多实例共享 */
static const rb_lock_ops_t g_irq_lock =
{
    .lock   = cortex_m_irq_lock,
    .unlock = cortex_m_irq_unlock,
    .ctx    = NULL
};
```

#### FreeRTOS 适配与推荐阻塞模式（RingBuffer + Task Notification）
```c
static uintptr_t freertos_crit_lock(void *ctx)
{
    (void)ctx;
    taskENTER_CRITICAL();
    return 0U;
}

static void freertos_crit_unlock(void *ctx, uintptr_t key)
{
    (void)ctx;
    (void)key;
    taskEXIT_CRITICAL();
}

static const rb_lock_ops_t g_rtos_crit_lock =
{
    .lock   = freertos_crit_lock,
    .unlock = freertos_crit_unlock,
    .ctx    = NULL
};

/* FreeRTOS 推荐高吞吐阻塞组合：RingBuffer（存数据）+ 直接任务通知（唤醒任务） */
void producer_isr(const uint8_t *data, size_t len)
{
    BaseType_t woken = pdFALSE;
    rb_push_batch(&rx_rb, data, len);
    vTaskNotifyGiveFromISR(consumer_task_handle, &woken);
    portYIELD_FROM_ISR(woken);
}

void consumer_task(void *arg)
{
    (void)arg;
    uint8_t buf[128];
    for (;;)
    {
        /* 无数据时挂起休眠，零 CPU 轮询消耗 */
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        size_t n;
        while ((n = rb_pop_batch(&rx_rb, buf, sizeof(buf))) > 0U)
        {
            handle_data(buf, n);
        }
    }
}
```

#### POSIX（Linux / macOS）
```c
static uintptr_t posix_mutex_lock(void *ctx)
{
    pthread_mutex_lock((pthread_mutex_t *)ctx);
    return 0U;
}

static void posix_mutex_unlock(void *ctx, uintptr_t key)
{
    (void)key;
    pthread_mutex_unlock((pthread_mutex_t *)ctx);
}
```

---

## 本地构建与运行单元测试（CMake + CTest）

```bash
cmake -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

---

## 编译期裁剪配置

可通过编译器 `-D` 参数，或在编译选项中指定 `#define RB_USER_CONFIG "my_rb_cfg.h"` 覆盖默认值：

| 配置宏 | 默认值 | 说明 |
| :--- | :--- | :--- |
| `RB_CFG_ENABLE_LOCK` | `1` | 是否启用每实例 `rb_lock_ops_t` 锁钩子（设为 `0` 裁剪锁字段，适合纯 SPSC 极致省 RAM） |
| `RB_CFG_ENABLE_STATS` | `1` | 是否启用峰值水位线与饱和溢出计数（设为 `0` 裁剪统计字段与逻辑） |
| `RB_BARRIER_ACQUIRE()` | 自动识别 | 自定义 Acquire 内存屏障（覆盖默认编译器识别） |
| `RB_BARRIER_RELEASE()` | 自动识别 | 自定义 Release 内存屏障（覆盖默认编译器识别） |

## 开源协议

本项目基于 [MIT License](LICENSE) 开源。
