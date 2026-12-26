# Portable Embedded Ring Buffer (C99)

一个轻量级、高性能、零外部依赖、高可移植性的通用环形缓冲区（Ring Buffer）C99 组件，适用于裸机微控制器（ARM Cortex-M / RISC-V / DSP）、RTOS（FreeRTOS / RT-Thread / Zephyr）以及桌面平台（Linux / Windows / macOS）。

## 核心特性

- **100% 槽位利用率与任意容量支持**：采用双倍镜像索引算法 `[0, 2 * capacity)`，支持任意容量 `capacity >= 1`（无 2 的幂限制，无判满槽位损耗），热路径不含取模（`%`）与除法（`/`）运算。
- **通用元素与单字节快路径**：支持字节流（`elem_size == 1` 自动走单字节直接赋值路径）以及任意定长结构体（如 CAN 帧、传感采样数据包等）。
- **灵活的并发模型**：
  - 默认提供无锁 SPSC 模式（`lock_ops == NULL`），内置跨编译器 `Acquire / Release` 内存屏障（自动适配 C11 `<stdatomic.h>`、GCC / Clang / ARMClang、Keil ARMCC v5、IAR、MSVC）。
  - 支持按实例注入并发锁钩子（`rb_lock_ops_t`），通过 `uintptr_t key` 状态字保证嵌套临界区安全，适配 MPSC / SPMC / MPMC 场景。
- **零拷贝线性块接口**：提供 `rb_write_claim / rb_write_commit` 与 `rb_read_claim / rb_read_commit`，支持外设 DMA 直接访问缓冲区物理连续内存段。
- **帧级原子操作与协议解析辅助**：提供全写/全不写接口 `rb_push_exact / rb_pop_exact`、随机偏移预览 `rb_peek_at` 以及零拷贝丢弃 `rb_skip`。
- **防御性安全与可裁剪诊断**：内置参数与乘法溢出校验、释放后清零防护、类型安全静态初始化宏 `RB_INIT_ARRAY()`，以及可编译期裁剪的峰值水位线、饱和溢出计数与精确占用率统计。

---

## 目录结构

```text
RingBuffer/
├── inc/
│   └── ring_buffer.h          # 公开 API 头文件
├── src/
│   └── ring_buffer.c          # 纯 ISO C99 核心实现
├── tests/
│   └── test_ring_buffer.c     # 独立 C99 单元测试套件
├── .github/
│   └── workflows/ci.yml       # GitHub Actions 多平台 CI 流水线
├── .clang-format              # Allman 代码风格配置
├── .gitattributes             # 跨平台 LF 换行符配置
├── .gitignore                 # Git 忽略规则
├── CHANGELOG.md               # 版本变更日志
├── CMakeLists.txt             # CMake 构建与 CTest 测试配置
├── LICENSE                    # MIT 开源协议
└── README.md                  # 项目说明文档
```

---

## 快速集成

将 `inc/ring_buffer.h` 与 `src/ring_buffer.c` 加入工程即可使用，无需引入任何第三方依赖。

### 1. 基础字节流（无锁 SPSC）

```c
#include "ring_buffer.h"

static rb_t uart_rx_rb;
RB_DECLARE_STORAGE(uart_rx_mem, uint8_t, 512);

void uart_init(void)
{
    RB_INIT_ARRAY(&uart_rx_rb, uart_rx_mem);
}

/* 生产者：例如串口接收中断 */
void uart_rx_isr(uint8_t byte)
{
    rb_push(&uart_rx_rb, &byte);
}

/* 消费者：主循环或处理任务 */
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

### 2. 零拷贝 DMA 发送

```c
static volatile size_t s_dma_tx_len = 0;

void uart_kick_dma_tx(rb_t *tx_rb)
{
    if (s_dma_tx_len > 0U)
    {
        return; /* DMA 发送进行中 */
    }

    const void *ptr = NULL;
    size_t len = rb_read_claim(tx_rb, &ptr);
    if (len > 0U)
    {
        s_dma_tx_len = len;
        HAL_UART_Transmit_DMA(&huart1, (uint8_t *)ptr, (uint16_t)len);
    }
}

void HAL_UART_TxCpltCallback(UART_HandleTypeDef *huart)
{
    (void)huart;
    rb_read_commit(&tx_rb, s_dma_tx_len);
    s_dma_tx_len = 0U;
    uart_kick_dma_tx(&tx_rb); /* 接续回绕后的剩余数据段 */
}
```

### 3. 多平台并发锁适配（MPSC / MPMC / 覆盖写场景）

#### 裸机 ARM Cortex-M（支持临界区嵌套）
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

static const rb_lock_ops_t g_irq_lock =
{
    .lock   = cortex_m_irq_lock,
    .unlock = cortex_m_irq_unlock,
    .ctx    = NULL
};
```

#### FreeRTOS 集成（临界区锁 + Direct-to-Task Notification 阻塞唤醒）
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

## 构建与单元测试（CMake + CTest）

```bash
cmake -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

---

## 编译期配置宏

可通过编译器 `-D` 选项或定义 `RB_USER_CONFIG` 指定配置头文件进行裁剪：

| 配置宏 | 默认值 | 说明 |
| :--- | :--- | :--- |
| `RB_CFG_ENABLE_LOCK` | `1` | 是否启用每实例 `rb_lock_ops_t` 锁钩子（设为 `0` 仅保留无锁 SPSC） |
| `RB_CFG_ENABLE_STATS` | `1` | 是否启用峰值水位线与饱和溢出计数（设为 `0` 裁剪统计字段） |
| `RB_BARRIER_ACQUIRE()` | 自动适配 | 自定义 Acquire 内存屏障 |
| `RB_BARRIER_RELEASE()` | 自动适配 | 自定义 Release 内存屏障 |

---

## 开源协议

本项目基于 [MIT License](LICENSE) 开源。
