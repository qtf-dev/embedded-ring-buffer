# 更新日志 (Changelog)

本文件遵循 [Keep a Changelog](https://keepachangelog.com/zh-CN/1.0.0/) 与 [语义化版本 (SemVer)](https://semver.org/lang/zh-CN/) 规范。

## [1.0.0] - 2026-12-25

### 新增 (Added)
- 基于双倍镜像索引 `[0, 2 * capacity)` 的 ISO C99 通用环形缓冲区实现，100% 槽位利用率，支持任意容量且热路径零除法。
- 跨编译器 `Acquire / Release` 内存屏障适配层（C11、GCC/Clang/ARMClang、Keil ARMCC v5、IAR、MSVC）。
- 每实例依赖注入式并发锁接口 `rb_lock_ops_t`（携带 `uintptr_t key` 嵌套安全状态字），默认 `NULL` 为无锁 SPSC。
- 零拷贝 DMA 线性块 API：`rb_write_claim / rb_write_commit` 与 `rb_read_claim / rb_read_commit`。
- 原子整批读写 `rb_push_exact / rb_pop_exact`、随机偏移预览 `rb_peek_at` 与零拷贝丢弃 `rb_skip`。
- 类型安全静态声明与初始化宏 `RB_DECLARE_STORAGE`、`RB_INIT_ARRAY`。
- 可裁剪运行期诊断统计（峰值水位线、饱和溢出计数与精确 `0..100%` 占用率）。
- 完整独立 C99 单元测试套件、CMake/CTest 脚本与 GitHub Actions 多平台 CI（GCC/Clang + ASan/UBSan + MSVC）。
