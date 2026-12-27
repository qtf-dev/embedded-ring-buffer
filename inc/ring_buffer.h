/**
 * @file    ring_buffer.h
 * @brief   可移植、无锁 SPSC / 可注入锁 MPMC 通用环形缓冲区组件 (ISO C99)
 *
 * @details
 * 核心设计亮点：
 * - 零外部依赖：纯标准 ISO C99，仅依赖 <stdbool.h> / <stddef.h> / <stdint.h> / <string.h>。
 * - 100% 槽位利用率（双倍镜像索引算法 [0, 2 * capacity)）：
 *     * 支持任意容量 capacity >= 1（不要求必须是 2 的幂，且不浪费 1 个判满槽位）。
 *     * 热路径完全消除低速的取模（%）与除法（/）指令。
 * - 通用元素支持 + 单字节快路径：既支持字节流（elem_size == 1 时免 memcpy 直接赋值），
 *   也支持任意定长结构体（如 CAN 帧、传感器采样包等）。
 * - 高解耦并发模型：
 *     * 默认无锁 SPSC（lock_ops == NULL），内置跨编译器 Acquire / Release 内存屏障。
 *     * 支持按实例依赖注入锁钩子（rb_lock_ops_t），带 uintptr_t 状态键以支持嵌套安全，
 *       轻松适配裸机开关中断、FreeRTOS 临界区/互斥锁、RT-Thread、Zephyr、POSIX 等。
 * - 零拷贝线性块接口（rb_write_claim/commit、rb_read_claim/commit）：
 *   可直接对接 UART / USB / SPI / ADC 的 DMA 收发，避免额外的数据拷贝。
 * - 原子整帧操作与协议解析助手：rb_push_exact / rb_pop_exact（全写或全不写，防止半帧撕裂）、
 *   rb_peek_at（任意偏移预览帧头）、rb_skip（零拷贝丢弃）。
 * - 高安全防线与可裁剪诊断：严格防 NULL / 乘法溢出 / 释放后误用，提供饱和溢出计数、
 *   峰值水位线与精确 0..100% 占用率统计，并可通过编译宏零开销裁剪。
 *
 * @note
 * 编译期配置宏（可通过编译器 -D 参数，或自定义头文件 RB_USER_CONFIG 覆盖）：
 *   - RB_USER_CONFIG       : 自定义配置头文件路径（例如 "ring_buffer_cfg.h"）
 *   - RB_CFG_ENABLE_LOCK   : 1（默认）启用每实例锁钩子；0 裁剪锁字段（纯 SPSC 极致精简）
 *   - RB_CFG_ENABLE_STATS  : 1（默认）启用峰值水位线与溢出计数；0 裁剪统计字段
 *   - RB_BARRIER_ACQUIRE() : 自定义 Acquire 内存屏障（用于特殊芯片/工具链覆盖默认实现）
 *   - RB_BARRIER_RELEASE() : 自定义 Release 内存屏障（用于特殊芯片/工具链覆盖默认实现）
 */

#ifndef RING_BUFFER_H
#define RING_BUFFER_H

#ifdef __cplusplus
extern "C"
{
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ========================================================================= *
 * 组件语义化版本号
 * ========================================================================= */

#define RB_VERSION_MAJOR        1U
#define RB_VERSION_MINOR        0U
#define RB_VERSION_PATCH        0U
#define RB_VERSION_CODE         ((RB_VERSION_MAJOR * 10000U) + (RB_VERSION_MINOR * 100U) + RB_VERSION_PATCH)

/* ========================================================================= *
 * 可选的用户编译期配置
 * ========================================================================= */

#ifdef RB_USER_CONFIG
#include RB_USER_CONFIG
#endif

/** 是否启用每实例可插拔锁钩子（1：启用；0：仅无锁 SPSC，节省句柄 RAM） */
#ifndef RB_CFG_ENABLE_LOCK
#define RB_CFG_ENABLE_LOCK      1
#endif

/** 是否启用运行期诊断统计：峰值水位线与饱和溢出计数（1：启用；0：裁剪） */
#ifndef RB_CFG_ENABLE_STATS
#define RB_CFG_ENABLE_STATS     1
#endif

/* ========================================================================= *
 * 类型与状态码定义
 * ========================================================================= */

/**
 * @brief 生命周期与校验类接口返回状态码
 */
typedef enum
{
    RB_OK = 0,          /**< 操作成功 */
    RB_ERR_PARAM,       /**< 参数非法（空指针、容量/元素大小为 0、乘法或容量溢出） */
    RB_ERR_NOT_INIT,    /**< 缓冲区句柄未初始化或已反初始化 */
    RB_ERR_FULL,        /**< 剩余空间不足 */
    RB_ERR_EMPTY        /**< 可读数据不足 */
} rb_status_t;

#if RB_CFG_ENABLE_LOCK
/**
 * @brief 加锁 / 进入临界区回调函数类型
 * @param ctx  用户自定义上下文（例如互斥锁句柄；裸机开关中断场景可为 NULL）
 * @return 保存的锁状态键（例如 Cortex-M 的 PRIMASK 或 FreeRTOS ISR 中断状态字），
 *         该值会原样传给配对的解锁回调，从而保证嵌套临界区的绝对安全。
 */
typedef uintptr_t (*rb_lock_fn)(void *ctx);

/**
 * @brief 解锁 / 退出临界区回调函数类型
 * @param ctx  用户自定义上下文
 * @param key  由配对的 rb_lock_fn 返回的状态键
 */
typedef void (*rb_unlock_fn)(void *ctx, uintptr_t key);

/**
 * @brief 每实例并发锁接口结构体（依赖注入）
 * @note  对于无状态锁（如全局中断开关），可将此结构体声明为 static const 放入 Flash 共享。
 */
typedef struct
{
    rb_lock_fn   lock;      /**< 加锁 / 进入临界区回调 */
    rb_unlock_fn unlock;    /**< 解锁 / 退出临界区回调 */
    void        *ctx;       /**< 可选上下文指针 */
} rb_lock_ops_t;
#endif /* RB_CFG_ENABLE_LOCK */

/**
 * @brief 运行期诊断统计快照（由 rb_get_stats() 填充）
 */
typedef struct
{
    size_t   used;          /**< 当前已存元素个数 */
    size_t   free;          /**< 当前剩余空闲槽位数 */
    size_t   capacity;      /**< 缓冲区总容量（元素个数） */
    size_t   peak_used;     /**< 历史峰值占用元素数（裁剪统计时为 0） */
    uint32_t overflow_cnt;  /**< 累计丢弃/被覆盖的元素总数，饱和于 UINT32_MAX（裁剪统计时为 0） */
    uint8_t  usage_pct;     /**< 当前占用率百分比 [0..100] */
    uint8_t  peak_pct;      /**< 历史峰值占用率百分比 [0..100]（裁剪统计时为 0） */
} rb_stats_t;

/**
 * @brief 环形缓冲区控制块（句柄）
 * @warning 请将所有成员视为私有字段，始终通过公开 API 访问，切勿直接修改内部字段。
 */
typedef struct
{
    uint8_t             *buffer;        /**< 外部传入的底层存储内存指针 */
    size_t               capacity;      /**< 总容量（元素个数，100% 全部可用） */
    size_t               cap2;          /**< 预计算的 2 * capacity，用于双倍镜像索引 */
    size_t               elem_size;     /**< 单个元素的字节大小 */
    volatile size_t      head;          /**< 写镜像索引，范围 [0, 2 * capacity) */
    volatile size_t      tail;          /**< 读镜像索引，范围 [0, 2 * capacity) */
#if RB_CFG_ENABLE_LOCK
    const rb_lock_ops_t *lock_ops;      /**< 可选并发锁钩子（NULL 表示无锁 SPSC 模式） */
#endif
#if RB_CFG_ENABLE_STATS
    volatile size_t      peak_used;     /**< 历史峰值占用（仅由生产者侧更新，不破坏 SPSC 无锁性） */
    volatile uint32_t    overflow_cnt;  /**< 饱和累加的溢出/丢弃元素计数（仅由生产者侧更新） */
#endif
} rb_t;

/* ========================================================================= *
 * 类型安全的静态分配辅助宏
 * ========================================================================= */

/** 声明静态强类型底层存储数组（容量为 capacity 个 type 元素） */
#define RB_DECLARE_STORAGE(name, type, capacity) \
    static type name[(capacity)]

/** 直接基于强类型数组初始化环形缓冲区（编译期自动推导元素个数与单元素大小，防止传参错误） */
#define RB_INIT_ARRAY(rb, arr) \
    rb_init((rb), (arr), (sizeof(arr) / sizeof((arr)[0])), sizeof((arr)[0]))

/* ========================================================================= *
 * 生命周期与配置接口
 * ========================================================================= */

/**
 * @brief 以无锁 SPSC 模式初始化环形缓冲区
 * @param rb         环形缓冲区句柄指针
 * @param buffer     用户提供的静态/外部存储区，大小至少为 (capacity * elem_size) 字节
 * @param capacity   最大元素容量（必须 >= 1；100% 槽位全部可用）
 * @param elem_size  单个元素的字节大小（必须 >= 1）
 * @return RB_OK 表示成功；参数非法或字节总大小溢出返回 RB_ERR_PARAM
 */
rb_status_t rb_init(rb_t *rb, void *buffer, size_t capacity, size_t elem_size);

#if RB_CFG_ENABLE_LOCK
/**
 * @brief 初始化环形缓冲区并同时绑定并发锁钩子
 * @param rb         环形缓冲区句柄指针
 * @param buffer     用户提供的底层存储区
 * @param capacity   最大元素容量（>= 1）
 * @param elem_size  单个元素字节大小（>= 1）
 * @param lock_ops   并发锁钩子（传 NULL 表示无锁 SPSC；若非 NULL 则 lock 与 unlock 均不能为空）
 * @return RB_OK 表示成功；参数非法返回 RB_ERR_PARAM
 */
rb_status_t rb_init_ex(rb_t *rb, void *buffer, size_t capacity, size_t elem_size,
                       const rb_lock_ops_t *lock_ops);

/**
 * @brief 为已初始化的环形缓冲区绑定或卸载并发锁钩子
 * @note  请在并发访问开始前，或确认无其他上下文正在操作该缓冲区时调用。
 */
rb_status_t rb_set_lock(rb_t *rb, const rb_lock_ops_t *lock_ops);
#endif /* RB_CFG_ENABLE_LOCK */

/**
 * @brief 清空缓冲区中的所有数据（将 head 与 tail 复位为 0）
 * @note  保留底层内存绑定、锁钩子与历史统计计数（如需清除统计请调用 rb_reset_stats()）。
 *        无锁 SPSC 模式下，请在生产者与消费者均静止时调用。
 */
rb_status_t rb_reset(rb_t *rb);

/**
 * @brief 反初始化环形缓冲区并清零控制块，防止释放后误用（use-after-deinit）
 * @note  本函数不负责释放用户传入的外部 buffer 内存。
 */
void rb_deinit(rb_t *rb);

/* ========================================================================= *
 * 写入 / 入队接口
 * ========================================================================= */

/**
 * @brief 写入单个元素（缓冲区满时失败，并将 overflow_cnt 加 1）
 * @return true 写入成功；false 缓冲区满或参数非法
 */
bool rb_push(rb_t *rb, const void *elem);

/**
 * @brief 批量写入最多 count 个元素（空闲空间不足时允许部分写入，剩余未写部分计入 overflow_cnt）
 * @return 实际成功写入的元素个数
 */
size_t rb_push_batch(rb_t *rb, const void *elems, size_t count);

/**
 * @brief 原子整批写入：要么将全部 count 个元素一次性写入，要么 1 个都不写（防止协议帧/日志被截断）
 * @return true 全部写入成功；false 空间不足或参数非法（0 个写入）
 */
bool rb_push_exact(rb_t *rb, const void *elems, size_t count);

/**
 * @brief 写入单个元素，若缓冲区已满则自动覆盖最旧的 1 个元素
 * @warning 满载覆盖时会修改 tail 指针！在并发生产/消费场景下，必须配置 lock_ops 锁保护。
 * @return true 写入成功；false 参数非法
 */
bool rb_push_overwrite(rb_t *rb, const void *elem);

/**
 * @brief 批量写入 count 个元素，空间不足时自动挤出最旧数据。
 *        若 count > capacity，则仅保留输入数组末尾最新的 capacity 个元素。
 * @warning 发生覆盖时会修改 tail 指针！在并发场景下必须配置 lock_ops 锁保护。
 * @return 实际留存在缓冲区中的写入元素个数，即 min(count, capacity)
 */
size_t rb_push_batch_overwrite(rb_t *rb, const void *elems, size_t count);

/* ========================================================================= *
 * 读取 / 出队 / 预览 / 跳过接口
 * ========================================================================= */

/**
 * @brief 弹出最旧的单个元素
 * @return true 弹出成功；false 缓冲区为空或参数非法
 */
bool rb_pop(rb_t *rb, void *out_elem);

/**
 * @brief 批量弹出最多 count 个元素
 * @return 实际成功弹出的元素个数
 */
size_t rb_pop_batch(rb_t *rb, void *out_elems, size_t count);

/**
 * @brief 原子整批弹出：仅当可用数据 >= count 时才全部弹出，否则 1 个都不弹
 * @return true 全部弹出成功；false 可用数据不足或参数非法（0 个弹出）
 */
bool rb_pop_exact(rb_t *rb, void *out_elems, size_t count);

/**
 * @brief 预览队首（最旧）的单个元素，不移动 tail 指针
 * @return true 拷贝成功；false 缓冲区为空或参数非法
 */
bool rb_peek(const rb_t *rb, void *out_elem);

/**
 * @brief 从距队首 offset 个元素的位置开始，预览最多 count 个元素（不消耗数据）
 * @param rb         环形缓冲区句柄
 * @param offset     跳过最旧元素的逻辑偏移量（0 表示从队首开始）
 * @param out_elems  接收预览数据的外部缓存
 * @param count      期望预览的最大元素个数
 * @return 实际拷贝到 out_elems 的元素个数
 */
size_t rb_peek_at(const rb_t *rb, size_t offset, void *out_elems, size_t count);

/**
 * @brief 零拷贝丢弃最旧的最多 count 个元素（仅推进 tail 指针，不拷贝数据）
 * @return 实际丢弃的元素个数
 */
size_t rb_skip(rb_t *rb, size_t count);

/* ========================================================================= *
 * 零拷贝线性块接口（适用于 DMA 收发 / 外设直写 / 原地格式化）
 * ========================================================================= */

/**
 * @brief 申请从当前写位置 head 开始的最长一段“物理连续”可写内存块
 * @param rb       环形缓冲区句柄
 * @param out_ptr  输出可写内存首地址（返回值为 0 时置为 NULL）
 * @return 该连续块可写入的元素个数（因尾部回绕边界，可能小于 rb_get_free()）
 * @note  适用于单生产者 DMA 接收或直接写入，写完数据后必须调用 rb_write_commit() 提交。
 */
size_t rb_write_claim(rb_t *rb, void **out_ptr);

/**
 * @brief 提交通过 rb_write_claim() 获取的连续块中实际写入的 count 个元素
 * @param rb     环形缓冲区句柄
 * @param count  实际写入的元素个数（内部会自动安全钳位，防止越界破坏指针）
 * @return 实际提交的元素个数
 */
size_t rb_write_commit(rb_t *rb, size_t count);

/**
 * @brief 申请从当前读位置 tail 开始的最长一段“物理连续”可读内存块
 * @param rb       环形缓冲区句柄
 * @param out_ptr  输出可读内存首地址（返回值为 0 时置为 NULL）
 * @return 该连续块可读取的元素个数（因尾部回绕边界，可能小于 rb_get_used()）
 * @note  适用于单消费者 DMA 发送或零拷贝解析，消费完毕后必须调用 rb_read_commit() 释放。
 */
size_t rb_read_claim(const rb_t *rb, const void **out_ptr);

/**
 * @brief 释放通过 rb_read_claim() 获取的连续块中已消费完毕的 count 个元素
 * @param rb     环形缓冲区句柄
 * @param count  实际消费的元素个数（内部会自动安全钳位）
 * @return 实际释放的元素个数
 */
size_t rb_read_commit(rb_t *rb, size_t count);

/* ========================================================================= *
 * 状态查询与诊断统计接口
 * ========================================================================= */

/** @brief 获取缓冲区总容量（元素个数） */
size_t rb_get_capacity(const rb_t *rb);

/** @brief 获取单个元素的字节大小 */
size_t rb_get_elem_size(const rb_t *rb);

/** @brief 获取当前已存储的元素个数 */
size_t rb_get_used(const rb_t *rb);

/** @brief 获取当前剩余可写入的空闲元素个数 */
size_t rb_get_free(const rb_t *rb);

/** @brief 判断缓冲区是否为空（句柄未初始化时也返回 true） */
bool rb_is_empty(const rb_t *rb);

/** @brief 判断缓冲区是否已满 */
bool rb_is_full(const rb_t *rb);

/** @brief 判断自初始化或上次 rb_reset_stats() 以来是否发生过溢出/丢弃 */
bool rb_has_overflowed(const rb_t *rb);

/** @brief 获取累计溢出/丢弃的元素总数（饱和上限为 UINT32_MAX） */
uint32_t rb_get_overflow_count(const rb_t *rb);

/** @brief 获取历史峰值占用元素个数 */
size_t rb_get_peak_used(const rb_t *rb);

/** @brief 获取完整的运行期诊断快照（含精确 0..100% 当前占用率与峰值占用率） */
rb_status_t rb_get_stats(const rb_t *rb, rb_stats_t *out_stats);

/** @brief 清零诊断统计计数（peak_used 与 overflow_cnt），不影响缓冲区内现有数据 */
void rb_reset_stats(rb_t *rb);

#ifdef __cplusplus
}
#endif

#endif /* RING_BUFFER_H */
