/**
 * @file    test_ring_buffer.c
 * @brief   ring_buffer 独立 C99 单元测试套件（零外部测试框架依赖，Allman 风格）
 */

#include "ring_buffer.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_tests_run    = 0;
static int g_tests_failed = 0;

/* 断言条件为真，失败时打印文件名与行号 */
#define ASSERT_TRUE(cond)                                                          \
    do                                                                             \
    {                                                                              \
        if (!(cond))                                                               \
        {                                                                          \
            fprintf(stderr, "  [FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
            g_tests_failed++;                                                      \
            return;                                                                \
        }                                                                          \
    } while (0)

/* 断言两个整数值相等，失败时打印期望值与实际值 */
#define ASSERT_EQ(a, b)                                                            \
    do                                                                             \
    {                                                                              \
        if ((a) != (b))                                                            \
        {                                                                          \
            fprintf(stderr, "  [FAIL] %s:%d: %s != %s (%llu != %llu)\n",           \
                    __FILE__, __LINE__, #a, #b,                                    \
                    (unsigned long long)(a), (unsigned long long)(b));             \
            g_tests_failed++;                                                      \
            return;                                                                \
        }                                                                          \
    } while (0)

/* 运行单个测试用例并打印结果 */
#define RUN_TEST(fn)                                                               \
    do                                                                             \
    {                                                                              \
        int before = g_tests_failed;                                               \
        g_tests_run++;                                                             \
        fn();                                                                      \
        if (g_tests_failed == before)                                              \
        {                                                                          \
            printf("[PASS] %s\n", #fn);                                            \
        }                                                                          \
    } while (0)

/* ========================================================================= *
 * 模拟锁（Mock Lock）：用于验证依赖注入锁的配对调用与状态键传递
 * ========================================================================= */

typedef struct
{
    int       lock_calls;
    int       unlock_calls;
    int       depth;
    uintptr_t magic_key;
} mock_lock_ctx_t;

static uintptr_t mock_lock(void *ctx)
{
    mock_lock_ctx_t *m = (mock_lock_ctx_t *)ctx;
    m->lock_calls++;
    m->depth++;
    return m->magic_key + (uintptr_t)m->depth;
}

static void mock_unlock(void *ctx, uintptr_t key)
{
    mock_lock_ctx_t *m = (mock_lock_ctx_t *)ctx;
    /* 校验 unlock 收到的 key 与 lock 返回的 key 完全一致 */
    if (key == (m->magic_key + (uintptr_t)m->depth))
    {
        m->unlock_calls++;
        m->depth--;
    }
}

/* ========================================================================= *
 * 测试用例集
 * ========================================================================= */

/** 测试 1：初始化防御性参数校验、乘法溢出拦截与反初始化安全防护 */
static void test_init_validation_and_deinit(void)
{
    rb_t rb;
    uint8_t buf[16];

    ASSERT_EQ(rb_init(NULL, buf, 16U, 1U), RB_ERR_PARAM);
    ASSERT_EQ(rb_init(&rb, NULL, 16U, 1U), RB_ERR_PARAM);
    ASSERT_EQ(rb_init(&rb, buf, 0U, 1U), RB_ERR_PARAM);
    ASSERT_EQ(rb_init(&rb, buf, 16U, 0U), RB_ERR_PARAM);
    ASSERT_EQ(rb_init(&rb, buf, (SIZE_MAX / 2U) + 1U, 1U), RB_ERR_PARAM);
    ASSERT_EQ(rb_init(&rb, buf, 1024U, (SIZE_MAX / 512U)), RB_ERR_PARAM);

    ASSERT_EQ(rb_init(&rb, buf, 16U, 1U), RB_OK);
    ASSERT_EQ(rb_get_capacity(&rb), 16U);
    ASSERT_EQ(rb_get_elem_size(&rb), 1U);
    ASSERT_EQ(rb_get_used(&rb), 0U);
    ASSERT_EQ(rb_get_free(&rb), 16U);
    ASSERT_TRUE(rb_is_empty(&rb));
    ASSERT_TRUE(!rb_is_full(&rb));

    /* 反初始化后再次操作必须安全失败，不能踩内存 */
    rb_deinit(&rb);
    ASSERT_TRUE(rb_is_empty(&rb));
    ASSERT_EQ(rb_get_capacity(&rb), 0U);
    ASSERT_TRUE(!rb_push(&rb, &buf[0]));
    ASSERT_EQ(rb_reset(&rb), RB_ERR_NOT_INIT);
}

/** 测试 2：极限边界 capacity == 1，验证 100% 槽位利用与单槽覆盖 */
static void test_capacity_one_full_utilization(void)
{
    rb_t rb;
    uint8_t storage[1];
    uint8_t v = 0xA5U;
    uint8_t out = 0U;

    ASSERT_EQ(RB_INIT_ARRAY(&rb, storage), RB_OK);
    ASSERT_EQ(rb_get_capacity(&rb), 1U);
    ASSERT_EQ(rb_get_free(&rb), 1U);

    ASSERT_TRUE(rb_push(&rb, &v));
    ASSERT_TRUE(rb_is_full(&rb));
    ASSERT_EQ(rb_get_used(&rb), 1U);
    ASSERT_EQ(rb_get_free(&rb), 0U);

    /* 满载再次写入应失败并记录 1 次溢出 */
    v = 0x5AU;
    ASSERT_TRUE(!rb_push(&rb, &v));
    ASSERT_TRUE(rb_has_overflowed(&rb));
    ASSERT_EQ(rb_get_overflow_count(&rb), 1U);

    /* 覆盖写应正确替换掉唯一槽位中的旧值 */
    ASSERT_TRUE(rb_push_overwrite(&rb, &v));
    ASSERT_EQ(rb_get_overflow_count(&rb), 2U);
    ASSERT_TRUE(rb_pop(&rb, &out));
    ASSERT_EQ(out, 0x5AU);
    ASSERT_TRUE(rb_is_empty(&rb));
}

/** 测试 3：非 2 的幂容量（质数 7）多轮高频回绕压测 */
static void test_non_power_of_two_wraparound(void)
{
    rb_t rb;
    uint8_t storage[7]; /* 故意选取质数容量验证镜像索引算法 */
    uint8_t in[7]  = {10, 11, 12, 13, 14, 15, 16};
    uint8_t out[7] = {0};

    ASSERT_EQ(RB_INIT_ARRAY(&rb, storage), RB_OK);

    /* 连续 20 轮跨越物理尾部回绕读写 */
    for (int cycle = 0; cycle < 20; cycle++)
    {
        ASSERT_EQ(rb_push_batch(&rb, in, 5U), 5U);
        ASSERT_EQ(rb_get_used(&rb), 5U);
        ASSERT_EQ(rb_pop_batch(&rb, out, 3U), 3U);
        ASSERT_EQ(out[0], 10U);
        ASSERT_EQ(out[1], 11U);
        ASSERT_EQ(out[2], 12U);

        /* 再写入 5 字节，正好填满全部 7/7 槽位（100% 满载） */
        ASSERT_EQ(rb_push_batch(&rb, in, 5U), 5U);
        ASSERT_TRUE(rb_is_full(&rb));
        ASSERT_EQ(rb_get_used(&rb), 7U);

        ASSERT_EQ(rb_pop_batch(&rb, out, 7U), 7U);
        ASSERT_EQ(out[0], 13U);
        ASSERT_EQ(out[1], 14U);
        ASSERT_EQ(out[2], 10U);
        ASSERT_EQ(out[6], 14U);
        ASSERT_TRUE(rb_is_empty(&rb));
    }
}

typedef struct
{
    uint32_t id;
    uint16_t len;
    uint8_t  data[6];
} can_msg_t;

/** 测试 4：任意定长结构体元素 + 原子整帧 push_exact/pop_exact + 偏移预览 peek_at */
static void test_generic_struct_elements_and_exact_ops(void)
{
    rb_t rb;
    RB_DECLARE_STORAGE(storage, can_msg_t, 5);
    ASSERT_EQ(RB_INIT_ARRAY(&rb, storage), RB_OK);

    can_msg_t batch[3];
    for (uint32_t i = 0; i < 3U; i++)
    {
        batch[i].id = 0x100U + i;
        batch[i].len = (uint16_t)(i + 1U);
        memset(batch[i].data, (int)(0xA0U + i), sizeof(batch[i].data));
    }

    ASSERT_TRUE(rb_push_exact(&rb, batch, 3U));
    ASSERT_EQ(rb_get_used(&rb), 3U);

    /* 剩余仅 2 槽，整批写入 3 帧必须原子失败（1 帧都不写入） */
    ASSERT_TRUE(!rb_push_exact(&rb, batch, 3U));
    ASSERT_EQ(rb_get_used(&rb), 3U);
    ASSERT_EQ(rb_get_overflow_count(&rb), 3U);

    /* 仅有 3 帧，整批弹出 4 帧必须原子失败（1 帧都不弹出） */
    can_msg_t out[4];
    ASSERT_TRUE(!rb_pop_exact(&rb, out, 4U));
    ASSERT_EQ(rb_get_used(&rb), 3U);

    /* 预览偏移量 1 的第 2 帧结构体，不改变队列状态 */
    can_msg_t mid;
    ASSERT_EQ(rb_peek_at(&rb, 1U, &mid, 1U), 1U);
    ASSERT_EQ(mid.id, 0x101U);
    ASSERT_EQ(mid.data[0], 0xA1U);

    /* 整批弹出 3 帧成功 */
    ASSERT_TRUE(rb_pop_exact(&rb, out, 3U));
    ASSERT_EQ(out[0].id, 0x100U);
    ASSERT_EQ(out[2].id, 0x102U);
    ASSERT_TRUE(rb_is_empty(&rb));
}

/** 测试 5：批量覆盖写与超大容量输入截断保留最新数据 */
static void test_batch_overwrite_and_oversized_input(void)
{
    rb_t rb;
    uint8_t storage[5];
    uint8_t init_data[3] = {1, 2, 3};
    uint8_t add_data[4]  = {4, 5, 6, 7};
    uint8_t big_data[9]  = {10, 20, 30, 40, 50, 60, 70, 80, 90};
    uint8_t out[5];

    ASSERT_EQ(RB_INIT_ARRAY(&rb, storage), RB_OK);
    ASSERT_EQ(rb_push_batch(&rb, init_data, 3U), 3U);

    /* 当前 [1,2,3]，空闲 2；覆盖写入 4 个 -> 挤出最旧的 1,2 -> 剩余 [3,4,5,6,7] */
    ASSERT_EQ(rb_push_batch_overwrite(&rb, add_data, 4U), 4U);
    ASSERT_EQ(rb_get_used(&rb), 5U);
    ASSERT_EQ(rb_get_overflow_count(&rb), 2U);
    ASSERT_EQ(rb_peek_at(&rb, 0U, out, 5U), 5U);
    ASSERT_EQ(out[0], 3U);
    ASSERT_EQ(out[4], 7U);

    /* 一次性写入 9 个元素到容量 5 的缓冲 -> 挤出原有 5 个 + 超出 4 个 = 累计丢弃再加 9；保留 [50..90] */
    ASSERT_EQ(rb_push_batch_overwrite(&rb, big_data, 9U), 5U);
    ASSERT_EQ(rb_get_overflow_count(&rb), 11U);
    ASSERT_EQ(rb_pop_batch(&rb, out, 5U), 5U);
    ASSERT_EQ(out[0], 50U);
    ASSERT_EQ(out[1], 60U);
    ASSERT_EQ(out[4], 90U);
}

/** 测试 6：零拷贝线性块申请/提交（模拟 DMA 收发跨边界回绕） */
static void test_zero_copy_linear_blocks(void)
{
    rb_t rb;
    uint8_t storage[6];
    ASSERT_EQ(RB_INIT_ARRAY(&rb, storage), RB_OK);

    /* 直接向底层连续内存写入 4 字节 */
    void *wptr = NULL;
    size_t wlen = rb_write_claim(&rb, &wptr);
    ASSERT_EQ(wlen, 6U);
    ASSERT_TRUE(wptr != NULL);
    memcpy(wptr, "ABCD", 4U);
    ASSERT_EQ(rb_write_commit(&rb, 4U), 4U);

    /* 零拷贝消费前 2 字节（"AB"） */
    const void *rptr = NULL;
    size_t rlen = rb_read_claim(&rb, &rptr);
    ASSERT_EQ(rlen, 4U);
    ASSERT_EQ(memcmp(rptr, "ABCD", 4U), 0);
    ASSERT_EQ(rb_read_commit(&rb, 2U), 2U);

    /* 此时 phys_tail=2, phys_head=4, 已用 2("CD"), 空闲 4（尾部 2 + 头部回绕 2） */
    wlen = rb_write_claim(&rb, &wptr);
    ASSERT_EQ(wlen, 2U); /* 第一段物理连续可写空间为尾部 2 字节 */
    memcpy(wptr, "EF", 2U);
    /* 故意传入越界提交量 99，验证内部安全钳位为 2 */
    ASSERT_EQ(rb_write_commit(&rb, 99U), 2U);

    /* 第二段线性写空间自动回绕到 storage[0]，长度 2 字节 */
    wlen = rb_write_claim(&rb, &wptr);
    ASSERT_EQ(wlen, 2U);
    ASSERT_TRUE(wptr == (void *)&storage[0]);
    memcpy(wptr, "GH", 2U);
    ASSERT_EQ(rb_write_commit(&rb, 2U), 2U);
    ASSERT_TRUE(rb_is_full(&rb));

    /* 分两段零拷贝读出全部数据："CDEF"（4 字节）+ "GH"（2 字节） */
    rlen = rb_read_claim(&rb, &rptr);
    ASSERT_EQ(rlen, 4U);
    ASSERT_EQ(memcmp(rptr, "CDEF", 4U), 0);
    ASSERT_EQ(rb_read_commit(&rb, 4U), 4U);

    rlen = rb_read_claim(&rb, &rptr);
    ASSERT_EQ(rlen, 2U);
    ASSERT_EQ(memcmp(rptr, "GH", 2U), 0);
    ASSERT_EQ(rb_read_commit(&rb, 2U), 2U);
    ASSERT_TRUE(rb_is_empty(&rb));
}

/** 测试 7：精确诊断统计（100% 满载精度）与依赖注入锁配对验证 */
static void test_stats_and_lock_injection(void)
{
    mock_lock_ctx_t lctx = {0, 0, 0, 0xCAFE0000UL};
    rb_lock_ops_t lock_ops = {mock_lock, mock_unlock, &lctx};
    rb_t rb;
    uint8_t storage[10];
    uint8_t data[10] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};

    /* 仅提供 lock 而缺少 unlock 的残缺锁结构体必须被拒绝 */
    rb_lock_ops_t bad_ops = {mock_lock, NULL, NULL};
    ASSERT_EQ(rb_init_ex(&rb, storage, 10U, 1U, &bad_ops), RB_ERR_PARAM);

    ASSERT_EQ(rb_init_ex(&rb, storage, 10U, 1U, &lock_ops), RB_OK);
    ASSERT_EQ(rb_push_batch(&rb, data, 10U), 10U);
    ASSERT_EQ(rb_skip(&rb, 5U), 5U);

    rb_stats_t stats;
    ASSERT_EQ(rb_get_stats(&rb, &stats), RB_OK);
    ASSERT_EQ(stats.used, 5U);
    ASSERT_EQ(stats.free, 5U);
    ASSERT_EQ(stats.capacity, 10U);
    ASSERT_EQ(stats.peak_used, 10U);
    ASSERT_EQ(stats.usage_pct, 50U);
    ASSERT_EQ(stats.peak_pct, 100U); /* 满载必须精确为 100%，无截断误差 */
    ASSERT_EQ(stats.overflow_cnt, 0U);

    /* 验证每一次加锁都严格对应一次解锁，且嵌套深度归零 */
    ASSERT_TRUE(lctx.lock_calls > 0);
    ASSERT_EQ(lctx.lock_calls, lctx.unlock_calls);
    ASSERT_EQ(lctx.depth, 0);

    /* 重置统计不影响缓冲区中现存数据 */
    rb_reset_stats(&rb);
    ASSERT_EQ(rb_get_peak_used(&rb), 0U);
    ASSERT_EQ(rb_get_used(&rb), 5U);
}

int main(void)
{
    RUN_TEST(test_init_validation_and_deinit);
    RUN_TEST(test_capacity_one_full_utilization);
    RUN_TEST(test_non_power_of_two_wraparound);
    RUN_TEST(test_generic_struct_elements_and_exact_ops);
    RUN_TEST(test_batch_overwrite_and_oversized_input);
    RUN_TEST(test_zero_copy_linear_blocks);
    RUN_TEST(test_stats_and_lock_injection);

    printf("\n测试汇总：共运行 %d 项，失败 %d 项\n", g_tests_run, g_tests_failed);
    return (g_tests_failed == 0) ? EXIT_SUCCESS : EXIT_FAILURE;
}
