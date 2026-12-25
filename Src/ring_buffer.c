/**
 * @file    ring_buffer.c
 * @brief   可移植、无锁 SPSC / 可注入锁 MPMC 通用环形缓冲区核心实现 (ISO C99, Allman 风格)
 */

#include "ring_buffer.h"
#include <string.h>

/* ========================================================================= *
 * 编译器与硬件平台可移植适配层
 * ========================================================================= */

#ifndef SIZE_MAX
    #define SIZE_MAX ((size_t)-1)
#endif

#if defined(_MSC_VER) && !defined(__cplusplus)
    #define RB_INLINE static __inline
#else
    #define RB_INLINE static inline
#endif

/*
 * Acquire / Release 内存屏障适配层
 * - 核心作用：禁止编译器乱序优化，并在弱内存序架构或带 DMA/多核总线的 MCU 上
 *   确保“数据区读写”绝对不会越过“head / tail 索引更新”被重排。
 * - 用户可通过编译选项或 RB_USER_CONFIG 提前定义 RB_BARRIER_ACQUIRE() /
 *   RB_BARRIER_RELEASE() 来覆盖下方默认实现。
 */
#if !defined(RB_BARRIER_ACQUIRE) || !defined(RB_BARRIER_RELEASE)

    #if defined(__STDC_VERSION__) && (__STDC_VERSION__ >= 201112L) && \
        !defined(__STDC_NO_ATOMICS__) && !defined(__CC_ARM)
        /* 标准 C11 原子内存栅栏（排除不支持 stdatomic.h 的 Keil AC5） */
        #include <stdatomic.h>
        #ifndef RB_BARRIER_ACQUIRE
            #define RB_BARRIER_ACQUIRE() atomic_thread_fence(memory_order_acquire)
        #endif
        #ifndef RB_BARRIER_RELEASE
            #define RB_BARRIER_RELEASE() atomic_thread_fence(memory_order_release)
        #endif

    #elif defined(__GNUC__) || defined(__clang__)
        /* GCC / Clang / Keil ARMClang (AC6) / RISC-V GCC */
        #if defined(__ATOMIC_ACQUIRE) && defined(__ATOMIC_RELEASE)
            #ifndef RB_BARRIER_ACQUIRE
                #define RB_BARRIER_ACQUIRE() __atomic_thread_fence(__ATOMIC_ACQUIRE)
            #endif
            #ifndef RB_BARRIER_RELEASE
                #define RB_BARRIER_RELEASE() __atomic_thread_fence(__ATOMIC_RELEASE)
            #endif
        #else
            #ifndef RB_BARRIER_ACQUIRE
                #define RB_BARRIER_ACQUIRE() __sync_synchronize()
            #endif
            #ifndef RB_BARRIER_RELEASE
                #define RB_BARRIER_RELEASE() __sync_synchronize()
            #endif
        #endif

    #elif defined(__CC_ARM)
        /* Keil ARM Compiler 5 (ARMCC v5)：内置编译屏障 + 硬件数据内存屏障 DMB */
        #if (defined(__TARGET_ARCH_ARM) && (__TARGET_ARCH_ARM >= 7)) || \
            (defined(__TARGET_ARCH_THUMB) && (__TARGET_ARCH_THUMB >= 3))
            #ifndef RB_BARRIER_ACQUIRE
                #define RB_BARRIER_ACQUIRE() \
                    do                       \
                    {                        \
                        __schedule_barrier();\
                        __dmb(0xF);          \
                        __schedule_barrier();\
                    } while (0)
            #endif
            #ifndef RB_BARRIER_RELEASE
                #define RB_BARRIER_RELEASE() \
                    do                       \
                    {                        \
                        __schedule_barrier();\
                        __dmb(0xF);          \
                        __schedule_barrier();\
                    } while (0)
            #endif
        #else
            #ifndef RB_BARRIER_ACQUIRE
                #define RB_BARRIER_ACQUIRE() __schedule_barrier()
            #endif
            #ifndef RB_BARRIER_RELEASE
                #define RB_BARRIER_RELEASE() __schedule_barrier()
            #endif
        #endif

    #elif defined(__ICCARM__)
        /* IAR Embedded Workbench for ARM */
        #include <intrinsics.h>
        #ifndef RB_BARRIER_ACQUIRE
            #define RB_BARRIER_ACQUIRE() __DMB()
        #endif
        #ifndef RB_BARRIER_RELEASE
            #define RB_BARRIER_RELEASE() __DMB()
        #endif

    #elif defined(_MSC_VER)
        /* Windows MSVC */
        #include <intrin.h>
        #if defined(_M_ARM64)
            #ifndef RB_BARRIER_ACQUIRE
                #define RB_BARRIER_ACQUIRE()         \
                    do                               \
                    {                                \
                        _ReadWriteBarrier();         \
                        __dmb(_ARM64_BARRIER_ISH);   \
                    } while (0)
            #endif
            #ifndef RB_BARRIER_RELEASE
                #define RB_BARRIER_RELEASE()         \
                    do                               \
                    {                                \
                        __dmb(_ARM64_BARRIER_ISH);   \
                        _ReadWriteBarrier();         \
                    } while (0)
            #endif
        #elif defined(_M_ARM)
            #ifndef RB_BARRIER_ACQUIRE
                #define RB_BARRIER_ACQUIRE()         \
                    do                               \
                    {                                \
                        _ReadWriteBarrier();         \
                        __dmb(_ARM_BARRIER_ISH);     \
                    } while (0)
            #endif
            #ifndef RB_BARRIER_RELEASE
                #define RB_BARRIER_RELEASE()         \
                    do                               \
                    {                                \
                        __dmb(_ARM_BARRIER_ISH);     \
                        _ReadWriteBarrier();         \
                    } while (0)
            #endif
        #else
            /* x86 / x64 TSO 强内存模型在硬件层面天然保证 Acquire/Release 语义，只需编译屏障 */
            #ifndef RB_BARRIER_ACQUIRE
                #define RB_BARRIER_ACQUIRE() _ReadWriteBarrier()
            #endif
            #ifndef RB_BARRIER_RELEASE
                #define RB_BARRIER_RELEASE() _ReadWriteBarrier()
            #endif
        #endif

    #else
        /* 未知工具链兜底：建议用户通过宏显式定义对应平台的内存屏障 */
        #ifndef RB_BARRIER_ACQUIRE
            #define RB_BARRIER_ACQUIRE() do { } while (0)
        #endif
        #ifndef RB_BARRIER_RELEASE
            #define RB_BARRIER_RELEASE() do { } while (0)
        #endif
    #endif

#endif /* !RB_BARRIER_ACQUIRE || !RB_BARRIER_RELEASE */

/* ========================================================================= *
 * 并发锁辅助宏
 * ========================================================================= */

#if RB_CFG_ENABLE_LOCK
#define RB_LOCK(rb, key)                                          \
    do                                                            \
    {                                                             \
        (key) = 0U;                                               \
        if ((rb)->lock_ops != NULL)                               \
        {                                                         \
            (key) = (rb)->lock_ops->lock((rb)->lock_ops->ctx);    \
        }                                                         \
    } while (0)

#define RB_UNLOCK(rb, key)                                        \
    do                                                            \
    {                                                             \
        if ((rb)->lock_ops != NULL)                               \
        {                                                         \
            (rb)->lock_ops->unlock((rb)->lock_ops->ctx, (key));   \
        }                                                         \
    } while (0)
#else
#define RB_LOCK(rb, key)   do { (void)(rb); (key) = 0U; } while (0)
#define RB_UNLOCK(rb, key) do { (void)(rb); (void)(key); } while (0)
#endif

/* ========================================================================= *
 * 内部数学与分段拷贝辅助函数（零除法、防溢出）
 * ========================================================================= */

/** 句柄合法性结构校验（同时可拦截未初始化或已 deinit 清零的句柄） */
RB_INLINE bool rb_is_valid(const rb_t *rb)
{
    return (rb != NULL) &&
           (rb->buffer != NULL) &&
           (rb->capacity > 0U) &&
           (rb->capacity <= (SIZE_MAX / 2U)) &&
           (rb->elem_size > 0U) &&
           (rb->cap2 == (rb->capacity << 1U));
}

/** 将镜像索引 [0, 2*cap) 映射为物理数组下标 [0, cap)，无需取模除法 */
RB_INLINE size_t rb_phys_idx(size_t idx, size_t cap)
{
    return (idx >= cap) ? (idx - cap) : idx;
}

/**
 * @brief 将镜像索引 idx 向前推进 n 步（模 cap2），满足 0 <= idx < cap2 且 0 <= n <= cap
 * @note  通过计算距边界余量 rem = cap2 - idx 避免 (idx + n) 发生无符号整数溢出，且无除法。
 */
RB_INLINE size_t rb_advance_idx(size_t idx, size_t n, size_t cap2)
{
    const size_t rem = cap2 - idx;
    return (n >= rem) ? (n - rem) : (idx + n);
}

/** 基于单次快照得到的 (head, tail) 计算已存元素个数，结果范围 [0, cap] */
RB_INLINE size_t rb_used_from_indices(size_t head, size_t tail, size_t cap2)
{
    return (head >= tail) ? (head - tail) : ((cap2 - tail) + head);
}

/** 分段写入底层环形内存（跨越物理尾部时自动拆分为 2 次 memcpy，不跨越时仅 1 次） */
RB_INLINE void rb_copy_in(rb_t *rb, size_t phys_head, const uint8_t *src, size_t count)
{
    const size_t elem_size = rb->elem_size;
    const size_t to_end    = rb->capacity - phys_head;
    const size_t first     = (count <= to_end) ? count : to_end;
    const size_t second    = count - first;

    memcpy(&rb->buffer[phys_head * elem_size], src, first * elem_size);
    if (second > 0U)
    {
        memcpy(rb->buffer, src + (first * elem_size), second * elem_size);
    }
}

/** 分段读出底层环形内存（最多 2 次 memcpy） */
RB_INLINE void rb_copy_out(const rb_t *rb, size_t phys_tail, uint8_t *dst, size_t count)
{
    const size_t elem_size = rb->elem_size;
    const size_t to_end    = rb->capacity - phys_tail;
    const size_t first     = (count <= to_end) ? count : to_end;
    const size_t second    = count - first;

    memcpy(dst, &rb->buffer[phys_tail * elem_size], first * elem_size);
    if (second > 0U)
    {
        memcpy(dst + (first * elem_size), rb->buffer, second * elem_size);
    }
}

/** 精确计算整型百分比 [0..100]，不引入 64 位软除法，且防止 32 位乘法溢出 */
RB_INLINE uint8_t rb_calc_percent(size_t part, size_t total)
{
    if ((total == 0U) || (part == 0U))
    {
        return 0U;
    }
    if (part >= total)
    {
        return 100U;
    }
    if (part <= (SIZE_MAX / 100U))
    {
        return (uint8_t)((part * 100U) / total);
    }
    return (uint8_t)(part / (total / 100U));
}

#if RB_CFG_ENABLE_STATS
/** 饱和累加溢出计数（满 UINT32_MAX 时锁死不回绕；仅由生产者侧调用） */
RB_INLINE void rb_record_overflow(rb_t *rb, size_t dropped)
{
    if (dropped == 0U)
    {
        return;
    }
    const uint32_t cur = rb->overflow_cnt;
    if ((dropped >= (size_t)UINT32_MAX) || ((uint32_t)dropped >= (UINT32_MAX - cur)))
    {
        rb->overflow_cnt = UINT32_MAX;
    }
    else
    {
        rb->overflow_cnt = cur + (uint32_t)dropped;
    }
}

/** 更新历史峰值水位线（仅由生产者侧调用，确保 SPSC 场景下无竞态） */
RB_INLINE void rb_update_peak(rb_t *rb, size_t used_now)
{
    if (used_now > rb->peak_used)
    {
        rb->peak_used = used_now;
    }
}
#else
#define rb_record_overflow(rb, dropped) do { (void)(rb); (void)(dropped); } while (0)
#define rb_update_peak(rb, used_now)    do { (void)(rb); (void)(used_now); } while (0)
#endif /* RB_CFG_ENABLE_STATS */

/* ========================================================================= *
 * 生命周期与配置接口实现
 * ========================================================================= */

rb_status_t rb_init(rb_t *rb, void *buffer, size_t capacity, size_t elem_size)
{
    if ((rb == NULL) || (buffer == NULL) || (capacity == 0U) || (elem_size == 0U))
    {
        return RB_ERR_PARAM;
    }

    /* 严防 cap2 = 2 * capacity 溢出，以及底层总字节数 capacity * elem_size 乘法溢出 */
    if ((capacity > (SIZE_MAX / 2U)) || (capacity > (SIZE_MAX / elem_size)))
    {
        return RB_ERR_PARAM;
    }

    memset(rb, 0, sizeof(*rb));
    rb->buffer    = (uint8_t *)buffer;
    rb->capacity  = capacity;
    rb->cap2      = capacity << 1U;
    rb->elem_size = elem_size;
    rb->head      = 0U;
    rb->tail      = 0U;

    return RB_OK;
}

#if RB_CFG_ENABLE_LOCK
rb_status_t rb_init_ex(rb_t *rb, void *buffer, size_t capacity, size_t elem_size,
                       const rb_lock_ops_t *lock_ops)
{
    if ((lock_ops != NULL) && ((lock_ops->lock == NULL) || (lock_ops->unlock == NULL)))
    {
        return RB_ERR_PARAM;
    }

    rb_status_t status = rb_init(rb, buffer, capacity, elem_size);
    if (status == RB_OK)
    {
        rb->lock_ops = lock_ops;
    }
    return status;
}

rb_status_t rb_set_lock(rb_t *rb, const rb_lock_ops_t *lock_ops)
{
    if (!rb_is_valid(rb))
    {
        return RB_ERR_NOT_INIT;
    }
    if ((lock_ops != NULL) && ((lock_ops->lock == NULL) || (lock_ops->unlock == NULL)))
    {
        return RB_ERR_PARAM;
    }

    rb->lock_ops = lock_ops;
    return RB_OK;
}
#endif /* RB_CFG_ENABLE_LOCK */

rb_status_t rb_reset(rb_t *rb)
{
    uintptr_t key;

    if (!rb_is_valid(rb))
    {
        return RB_ERR_NOT_INIT;
    }

    RB_LOCK(rb, key);
    rb->head = 0U;
    rb->tail = 0U;
    RB_BARRIER_RELEASE();
    RB_UNLOCK(rb, key);

    return RB_OK;
}

void rb_deinit(rb_t *rb)
{
    if (rb == NULL)
    {
        return;
    }
    memset(rb, 0, sizeof(*rb));
}

/* ========================================================================= *
 * 写入 / 入队接口实现
 * ========================================================================= */

bool rb_push(rb_t *rb, const void *elem)
{
    uintptr_t key;

    if (!rb_is_valid(rb) || (elem == NULL))
    {
        return false;
    }

    RB_LOCK(rb, key);

    const size_t cap  = rb->capacity;
    const size_t cap2 = rb->cap2;
    const size_t head = rb->head;
    const size_t tail = rb->tail;
    /* Acquire 屏障：确保在读取 tail 之后再向该空闲槽位写入，防止覆盖消费者尚未读完的数据 */
    RB_BARRIER_ACQUIRE();

    const size_t used = rb_used_from_indices(head, tail, cap2);
    if (used >= cap)
    {
        rb_record_overflow(rb, 1U);
        RB_UNLOCK(rb, key);
        return false;
    }

    const size_t phys_head = rb_phys_idx(head, cap);
    if (rb->elem_size == 1U)
    {
        /* 单字节流快路径：避免函数调用开销与乘法 */
        rb->buffer[phys_head] = *(const uint8_t *)elem;
    }
    else
    {
        memcpy(&rb->buffer[phys_head * rb->elem_size], elem, rb->elem_size);
    }

    /* Release 屏障：确保数据写入完全落入内存后，再发布新的 head 索引 */
    RB_BARRIER_RELEASE();
    rb->head = rb_advance_idx(head, 1U, cap2);
    rb_update_peak(rb, used + 1U);

    RB_UNLOCK(rb, key);
    return true;
}

size_t rb_push_batch(rb_t *rb, const void *elems, size_t count)
{
    uintptr_t key;

    if (!rb_is_valid(rb) || (elems == NULL) || (count == 0U))
    {
        return 0U;
    }

    RB_LOCK(rb, key);

    const size_t cap  = rb->capacity;
    const size_t cap2 = rb->cap2;
    const size_t head = rb->head;
    const size_t tail = rb->tail;
    RB_BARRIER_ACQUIRE();

    const size_t used     = rb_used_from_indices(head, tail, cap2);
    const size_t free_cnt = (used < cap) ? (cap - used) : 0U;

    if (free_cnt == 0U)
    {
        rb_record_overflow(rb, count);
        RB_UNLOCK(rb, key);
        return 0U;
    }

    const size_t to_write = (count < free_cnt) ? count : free_cnt;
    if (count > free_cnt)
    {
        rb_record_overflow(rb, count - free_cnt);
    }

    rb_copy_in(rb, rb_phys_idx(head, cap), (const uint8_t *)elems, to_write);

    RB_BARRIER_RELEASE();
    rb->head = rb_advance_idx(head, to_write, cap2);
    rb_update_peak(rb, used + to_write);

    RB_UNLOCK(rb, key);
    return to_write;
}

bool rb_push_exact(rb_t *rb, const void *elems, size_t count)
{
    uintptr_t key;

    if (!rb_is_valid(rb) || (elems == NULL))
    {
        return false;
    }
    if (count == 0U)
    {
        return true;
    }
    if (count > rb->capacity)
    {
        RB_LOCK(rb, key);
        rb_record_overflow(rb, count);
        RB_UNLOCK(rb, key);
        return false;
    }

    RB_LOCK(rb, key);

    const size_t cap  = rb->capacity;
    const size_t cap2 = rb->cap2;
    const size_t head = rb->head;
    const size_t tail = rb->tail;
    RB_BARRIER_ACQUIRE();

    const size_t used     = rb_used_from_indices(head, tail, cap2);
    const size_t free_cnt = (used < cap) ? (cap - used) : 0U;

    if (count > free_cnt)
    {
        rb_record_overflow(rb, count);
        RB_UNLOCK(rb, key);
        return false;
    }

    rb_copy_in(rb, rb_phys_idx(head, cap), (const uint8_t *)elems, count);

    RB_BARRIER_RELEASE();
    rb->head = rb_advance_idx(head, count, cap2);
    rb_update_peak(rb, used + count);

    RB_UNLOCK(rb, key);
    return true;
}

bool rb_push_overwrite(rb_t *rb, const void *elem)
{
    uintptr_t key;

    if (!rb_is_valid(rb) || (elem == NULL))
    {
        return false;
    }

    RB_LOCK(rb, key);

    const size_t cap  = rb->capacity;
    const size_t cap2 = rb->cap2;
    const size_t head = rb->head;
    const size_t tail = rb->tail;
    RB_BARRIER_ACQUIRE();

    const size_t used = rb_used_from_indices(head, tail, cap2);
    size_t new_used;

    if (used >= cap)
    {
        /* 缓冲区已满：同步推进 tail 挤出最旧的 1 个元素 */
        rb->tail = rb_advance_idx(tail, 1U, cap2);
        rb_record_overflow(rb, 1U);
        new_used = cap;
    }
    else
    {
        new_used = used + 1U;
    }

    const size_t phys_head = rb_phys_idx(head, cap);
    if (rb->elem_size == 1U)
    {
        rb->buffer[phys_head] = *(const uint8_t *)elem;
    }
    else
    {
        memcpy(&rb->buffer[phys_head * rb->elem_size], elem, rb->elem_size);
    }

    RB_BARRIER_RELEASE();
    rb->head = rb_advance_idx(head, 1U, cap2);
    rb_update_peak(rb, new_used);

    RB_UNLOCK(rb, key);
    return true;
}

size_t rb_push_batch_overwrite(rb_t *rb, const void *elems, size_t count)
{
    uintptr_t key;

    if (!rb_is_valid(rb) || (elems == NULL) || (count == 0U))
    {
        return 0U;
    }
    if (count > (SIZE_MAX / rb->elem_size))
    {
        return 0U;
    }

    /* 全程单次临界区保护：杜绝原版多段加锁导致的数据撕裂与 tail 回退竞态 */
    RB_LOCK(rb, key);

    const size_t cap       = rb->capacity;
    const size_t cap2      = rb->cap2;
    const size_t elem_size = rb->elem_size;
    const size_t head      = rb->head;
    const size_t tail      = rb->tail;
    RB_BARRIER_ACQUIRE();

    const size_t used  = rb_used_from_indices(head, tail, cap2);
    const uint8_t *src = (const uint8_t *)elems;

    if (count >= cap)
    {
        /* 输入量覆盖整个缓冲区：截取最新 cap 个元素，单次线性 memcpy 写入并重置索引 */
        const size_t excess  = count - cap;
        const size_t dropped = used + excess; /* 证明：used <= cap => used + (count - cap) <= count，绝不溢出 */

        if (dropped > 0U)
        {
            rb_record_overflow(rb, dropped);
        }

        memcpy(rb->buffer, src + (excess * elem_size), cap * elem_size);
        RB_BARRIER_RELEASE();
        rb->tail = 0U;
        rb->head = cap;
        rb_update_peak(rb, cap);

        RB_UNLOCK(rb, key);
        return cap;
    }

    const size_t free_cnt = (used < cap) ? (cap - used) : 0U;
    size_t new_used;

    if (count > free_cnt)
    {
        const size_t overwrite = count - free_cnt;
        rb->tail = rb_advance_idx(tail, overwrite, cap2);
        rb_record_overflow(rb, overwrite);
        new_used = cap;
    }
    else
    {
        new_used = used + count;
    }

    rb_copy_in(rb, rb_phys_idx(head, cap), src, count);

    RB_BARRIER_RELEASE();
    rb->head = rb_advance_idx(head, count, cap2);
    rb_update_peak(rb, new_used);

    RB_UNLOCK(rb, key);
    return count;
}

/* ========================================================================= *
 * 读取 / 出队 / 预览 / 跳过接口实现
 * ========================================================================= */

bool rb_pop(rb_t *rb, void *out_elem)
{
    uintptr_t key;

    if (!rb_is_valid(rb) || (out_elem == NULL))
    {
        return false;
    }

    RB_LOCK(rb, key);

    const size_t cap  = rb->capacity;
    const size_t cap2 = rb->cap2;
    const size_t head = rb->head;
    const size_t tail = rb->tail;
    /* Acquire 屏障：确保看到生产者发布的新 head 时，对应内存区数据已全部可见 */
    RB_BARRIER_ACQUIRE();

    if (head == tail)
    {
        RB_UNLOCK(rb, key);
        return false;
    }

    const size_t phys_tail = rb_phys_idx(tail, cap);
    if (rb->elem_size == 1U)
    {
        *(uint8_t *)out_elem = rb->buffer[phys_tail];
    }
    else
    {
        memcpy(out_elem, &rb->buffer[phys_tail * rb->elem_size], rb->elem_size);
    }

    /* Release 屏障：确保数据完全拷贝出来后，再推进 tail 归还槽位 */
    RB_BARRIER_RELEASE();
    rb->tail = rb_advance_idx(tail, 1U, cap2);

    RB_UNLOCK(rb, key);
    return true;
}

size_t rb_pop_batch(rb_t *rb, void *out_elems, size_t count)
{
    uintptr_t key;

    if (!rb_is_valid(rb) || (out_elems == NULL) || (count == 0U))
    {
        return 0U;
    }

    RB_LOCK(rb, key);

    const size_t cap  = rb->capacity;
    const size_t cap2 = rb->cap2;
    const size_t head = rb->head;
    const size_t tail = rb->tail;
    RB_BARRIER_ACQUIRE();

    const size_t used = rb_used_from_indices(head, tail, cap2);
    if (used == 0U)
    {
        RB_UNLOCK(rb, key);
        return 0U;
    }

    const size_t to_pop = (count < used) ? count : used;
    rb_copy_out(rb, rb_phys_idx(tail, cap), (uint8_t *)out_elems, to_pop);

    RB_BARRIER_RELEASE();
    rb->tail = rb_advance_idx(tail, to_pop, cap2);

    RB_UNLOCK(rb, key);
    return to_pop;
}

bool rb_pop_exact(rb_t *rb, void *out_elems, size_t count)
{
    uintptr_t key;

    if (!rb_is_valid(rb) || (out_elems == NULL))
    {
        return false;
    }
    if (count == 0U)
    {
        return true;
    }
    if (count > rb->capacity)
    {
        return false;
    }

    RB_LOCK(rb, key);

    const size_t cap  = rb->capacity;
    const size_t cap2 = rb->cap2;
    const size_t head = rb->head;
    const size_t tail = rb->tail;
    RB_BARRIER_ACQUIRE();

    const size_t used = rb_used_from_indices(head, tail, cap2);
    if (used < count)
    {
        RB_UNLOCK(rb, key);
        return false;
    }

    rb_copy_out(rb, rb_phys_idx(tail, cap), (uint8_t *)out_elems, count);

    RB_BARRIER_RELEASE();
    rb->tail = rb_advance_idx(tail, count, cap2);

    RB_UNLOCK(rb, key);
    return true;
}

bool rb_peek(const rb_t *rb, void *out_elem)
{
    uintptr_t key;

    if (!rb_is_valid(rb) || (out_elem == NULL))
    {
        return false;
    }

    RB_LOCK(rb, key);

    const size_t cap  = rb->capacity;
    const size_t head = rb->head;
    const size_t tail = rb->tail;
    RB_BARRIER_ACQUIRE();

    if (head == tail)
    {
        RB_UNLOCK(rb, key);
        return false;
    }

    const size_t phys_tail = rb_phys_idx(tail, cap);
    if (rb->elem_size == 1U)
    {
        *(uint8_t *)out_elem = rb->buffer[phys_tail];
    }
    else
    {
        memcpy(out_elem, &rb->buffer[phys_tail * rb->elem_size], rb->elem_size);
    }

    RB_UNLOCK(rb, key);
    return true;
}

size_t rb_peek_at(const rb_t *rb, size_t offset, void *out_elems, size_t count)
{
    uintptr_t key;

    if (!rb_is_valid(rb) || (out_elems == NULL) || (count == 0U))
    {
        return 0U;
    }

    RB_LOCK(rb, key);

    const size_t cap  = rb->capacity;
    const size_t cap2 = rb->cap2;
    const size_t head = rb->head;
    const size_t tail = rb->tail;
    RB_BARRIER_ACQUIRE();

    const size_t used = rb_used_from_indices(head, tail, cap2);
    if (offset >= used)
    {
        RB_UNLOCK(rb, key);
        return 0U;
    }

    const size_t avail     = used - offset;
    const size_t to_peek   = (count < avail) ? count : avail;
    const size_t start_idx = rb_advance_idx(tail, offset, cap2);

    rb_copy_out(rb, rb_phys_idx(start_idx, cap), (uint8_t *)out_elems, to_peek);

    RB_UNLOCK(rb, key);
    return to_peek;
}

size_t rb_skip(rb_t *rb, size_t count)
{
    uintptr_t key;

    if (!rb_is_valid(rb) || (count == 0U))
    {
        return 0U;
    }

    RB_LOCK(rb, key);

    const size_t cap2 = rb->cap2;
    const size_t head = rb->head;
    const size_t tail = rb->tail;
    RB_BARRIER_ACQUIRE();

    const size_t used = rb_used_from_indices(head, tail, cap2);
    if (used == 0U)
    {
        RB_UNLOCK(rb, key);
        return 0U;
    }

    const size_t to_skip = (count < used) ? count : used;
    RB_BARRIER_RELEASE();
    rb->tail = rb_advance_idx(tail, to_skip, cap2);

    RB_UNLOCK(rb, key);
    return to_skip;
}

/* ========================================================================= *
 * 零拷贝线性块接口实现
 * ========================================================================= */

size_t rb_write_claim(rb_t *rb, void **out_ptr)
{
    uintptr_t key;

    if (out_ptr != NULL)
    {
        *out_ptr = NULL;
    }
    if (!rb_is_valid(rb) || (out_ptr == NULL))
    {
        return 0U;
    }

    RB_LOCK(rb, key);

    const size_t cap  = rb->capacity;
    const size_t cap2 = rb->cap2;
    const size_t head = rb->head;
    const size_t tail = rb->tail;
    RB_BARRIER_ACQUIRE();

    const size_t used     = rb_used_from_indices(head, tail, cap2);
    const size_t free_cnt = (used < cap) ? (cap - used) : 0U;

    if (free_cnt == 0U)
    {
        RB_UNLOCK(rb, key);
        return 0U;
    }

    /* 物理连续可写长度 = min(剩余总空闲, 当前写指针到数组物理末尾的距离) */
    const size_t phys_head = rb_phys_idx(head, cap);
    const size_t to_end    = cap - phys_head;
    const size_t linear    = (free_cnt < to_end) ? free_cnt : to_end;

    *out_ptr = &rb->buffer[phys_head * rb->elem_size];

    RB_UNLOCK(rb, key);
    return linear;
}

size_t rb_write_commit(rb_t *rb, size_t count)
{
    uintptr_t key;

    if (!rb_is_valid(rb) || (count == 0U))
    {
        return 0U;
    }

    RB_LOCK(rb, key);

    const size_t cap  = rb->capacity;
    const size_t cap2 = rb->cap2;
    const size_t head = rb->head;
    const size_t tail = rb->tail;
    RB_BARRIER_ACQUIRE();

    const size_t used      = rb_used_from_indices(head, tail, cap2);
    const size_t free_cnt  = (used < cap) ? (cap - used) : 0U;
    const size_t phys_head = rb_phys_idx(head, cap);
    const size_t to_end    = cap - phys_head;
    const size_t max_lin   = (free_cnt < to_end) ? free_cnt : to_end;
    const size_t to_commit = (count < max_lin) ? count : max_lin;

    if (to_commit > 0U)
    {
        RB_BARRIER_RELEASE();
        rb->head = rb_advance_idx(head, to_commit, cap2);
        rb_update_peak(rb, used + to_commit);
    }

    RB_UNLOCK(rb, key);
    return to_commit;
}

size_t rb_read_claim(const rb_t *rb, const void **out_ptr)
{
    uintptr_t key;

    if (out_ptr != NULL)
    {
        *out_ptr = NULL;
    }
    if (!rb_is_valid(rb) || (out_ptr == NULL))
    {
        return 0U;
    }

    RB_LOCK(rb, key);

    const size_t cap  = rb->capacity;
    const size_t cap2 = rb->cap2;
    const size_t head = rb->head;
    const size_t tail = rb->tail;
    RB_BARRIER_ACQUIRE();

    const size_t used = rb_used_from_indices(head, tail, cap2);
    if (used == 0U)
    {
        RB_UNLOCK(rb, key);
        return 0U;
    }

    /* 物理连续可读长度 = min(当前可读总量, 当前读指针到数组物理末尾的距离) */
    const size_t phys_tail = rb_phys_idx(tail, cap);
    const size_t to_end    = cap - phys_tail;
    const size_t linear    = (used < to_end) ? used : to_end;

    *out_ptr = &rb->buffer[phys_tail * rb->elem_size];

    RB_UNLOCK(rb, key);
    return linear;
}

size_t rb_read_commit(rb_t *rb, size_t count)
{
    uintptr_t key;

    if (!rb_is_valid(rb) || (count == 0U))
    {
        return 0U;
    }

    RB_LOCK(rb, key);

    const size_t cap  = rb->capacity;
    const size_t cap2 = rb->cap2;
    const size_t head = rb->head;
    const size_t tail = rb->tail;
    RB_BARRIER_ACQUIRE();

    const size_t used      = rb_used_from_indices(head, tail, cap2);
    const size_t phys_tail = rb_phys_idx(tail, cap);
    const size_t to_end    = cap - phys_tail;
    const size_t max_lin   = (used < to_end) ? used : to_end;
    const size_t to_commit = (count < max_lin) ? count : max_lin;

    if (to_commit > 0U)
    {
        RB_BARRIER_RELEASE();
        rb->tail = rb_advance_idx(tail, to_commit, cap2);
    }

    RB_UNLOCK(rb, key);
    return to_commit;
}

/* ========================================================================= *
 * 状态查询与诊断统计接口实现
 * ========================================================================= */

size_t rb_get_capacity(const rb_t *rb)
{
    return rb_is_valid(rb) ? rb->capacity : 0U;
}

size_t rb_get_elem_size(const rb_t *rb)
{
    return rb_is_valid(rb) ? rb->elem_size : 0U;
}

size_t rb_get_used(const rb_t *rb)
{
    uintptr_t key;

    if (!rb_is_valid(rb))
    {
        return 0U;
    }

    RB_LOCK(rb, key);
    /* 单次快照读取 head 与 tail，彻底消除双读导致的 TOCTOU 下溢漏洞 */
    const size_t cap  = rb->capacity;
    const size_t cap2 = rb->cap2;
    const size_t head = rb->head;
    const size_t tail = rb->tail;
    RB_BARRIER_ACQUIRE();
    RB_UNLOCK(rb, key);

    const size_t used = rb_used_from_indices(head, tail, cap2);
    /* 对无锁第三方旁路观测进行安全钳位，避免返回值越界导致 get_free() 下溢 */
    return (used <= cap) ? used : cap;
}

size_t rb_get_free(const rb_t *rb)
{
    if (!rb_is_valid(rb))
    {
        return 0U;
    }
    const size_t used = rb_get_used(rb);
    return (used <= rb->capacity) ? (rb->capacity - used) : 0U;
}

bool rb_is_empty(const rb_t *rb)
{
    uintptr_t key;

    if (!rb_is_valid(rb))
    {
        return true;
    }

    RB_LOCK(rb, key);
    const bool empty = (rb->head == rb->tail);
    RB_UNLOCK(rb, key);
    return empty;
}

bool rb_is_full(const rb_t *rb)
{
    if (!rb_is_valid(rb))
    {
        return false;
    }
    return rb_get_used(rb) >= rb->capacity;
}

bool rb_has_overflowed(const rb_t *rb)
{
#if RB_CFG_ENABLE_STATS
    return rb_is_valid(rb) ? (rb->overflow_cnt > 0U) : false;
#else
    (void)rb;
    return false;
#endif
}

uint32_t rb_get_overflow_count(const rb_t *rb)
{
#if RB_CFG_ENABLE_STATS
    return rb_is_valid(rb) ? rb->overflow_cnt : 0U;
#else
    (void)rb;
    return 0U;
#endif
}

size_t rb_get_peak_used(const rb_t *rb)
{
#if RB_CFG_ENABLE_STATS
    return rb_is_valid(rb) ? rb->peak_used : 0U;
#else
    (void)rb;
    return 0U;
#endif
}

rb_status_t rb_get_stats(const rb_t *rb, rb_stats_t *out_stats)
{
    uintptr_t key;

    if (!rb_is_valid(rb))
    {
        return RB_ERR_NOT_INIT;
    }
    if (out_stats == NULL)
    {
        return RB_ERR_PARAM;
    }

    RB_LOCK(rb, key);
    const size_t cap  = rb->capacity;
    const size_t cap2 = rb->cap2;
    const size_t head = rb->head;
    const size_t tail = rb->tail;
    RB_BARRIER_ACQUIRE();
#if RB_CFG_ENABLE_STATS
    const size_t   peak = rb->peak_used;
    const uint32_t ovf  = rb->overflow_cnt;
#else
    const size_t   peak = 0U;
    const uint32_t ovf  = 0U;
#endif
    RB_UNLOCK(rb, key);

    size_t used = rb_used_from_indices(head, tail, cap2);
    if (used > cap)
    {
        used = cap;
    }

    out_stats->used         = used;
    out_stats->free         = cap - used;
    out_stats->capacity     = cap;
    out_stats->peak_used    = peak;
    out_stats->overflow_cnt = ovf;
    out_stats->usage_pct    = rb_calc_percent(used, cap);
    out_stats->peak_pct     = rb_calc_percent(peak, cap);

    return RB_OK;
}

void rb_reset_stats(rb_t *rb)
{
#if RB_CFG_ENABLE_STATS
    uintptr_t key;

    if (!rb_is_valid(rb))
    {
        return;
    }

    RB_LOCK(rb, key);
    rb->peak_used    = 0U;
    rb->overflow_cnt = 0U;
    RB_UNLOCK(rb, key);
#else
    (void)rb;
#endif
}
