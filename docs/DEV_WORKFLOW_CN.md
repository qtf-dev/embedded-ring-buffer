# 嵌入式 C 独立组件：标准专业开发、测试与 GitHub 发布全流程教程

这份教程梳理了工业界（如 Linux Kernel、`lwrb`、Zephyr、FreeRTOS 组件）开发一个**高复用、高可靠、可开源发布到 GitHub** 的嵌入式 C 基础库的标准工程流程。你可以把这套流程直接复用到 `RingBuffer`、接下来的 `Log` 以及你日后的所有组件开发中。

---

## 一、为什么要加 `tests/`（单元测试）？这是标准规范吗？

**是的，而且是区分“个人临时代码”与“专业工业级组件”的分水岭。**

在嵌入式开发中，很多初学者习惯“写完代码 → 烧录进板子 → 串口打印看两眼没崩就行”。但这种方式存在 4 个致命痛点：
1. **板上调试极慢且难以复现边界条件**：比如 `capacity == 1`、`SIZE_MAX` 乘法溢出、连续回绕 20 圈后的下标错位、零拷贝越界 commit 钳位等，靠人手在板子上测几乎不可能测全。
2. **改一处坏三处（回归缺陷）**：半年后你在另一个项目里优化了 `rb_push_batch`，怎么保证没把 `rb_peek_at` 或 `rb_push_batch_overwrite` 改坏？没有自动化测试就只能“祈祷”。
3. **硬件仿真器发现不了隐蔽内存越界**：单片机通常没有 MMU 内存保护，数组越界 1 字节可能当时不死机，跑三天后随机 HardFault。而在 PC 主机端跑测试时可以开启 **ASan（AddressSanitizer）** 和 **UBSan（UndefinedBehaviorSanitizer）**，越界 1 字节或有符号整数溢出**瞬间报错并精准定位到行号**！
4. **GitHub 开源信任背书**：别人（或将来的面试官/同事）打开你的 GitHub 仓库，看到绿色通过的 **GitHub Actions CI 徽章**（Linux GCC/Clang + Windows MSVC + ASan/UBSan 全自动测试通过），会立刻认可你的工程素养。

> **专业术语：Host-Based Unit Testing（宿主机单元测试）**  
> 嵌入式代码分为两层：**硬件无关核心层**（RingBuffer、Log、协议解析、滤波算法）和 **硬件相关适配层**（HAL/寄存器/DMA）。行业标准是把“硬件无关核心层”做到 100% 脱离 MCU 头文件，然后在 **PC 宿主机上用 GCC/Clang/MSVC + CTest + ASan/UBSan 秒级跑完所有边界测试**，最后再集成到 Keil/IAR 上板验证。

---

## 二、标准专业开发流程（7 步闭环）

```text
[1. 需求与边界定义] → [2. 架构与接口设计] → [3. 编码与可移植规范]
         ↑                                            ↓
[7. 版本发布与复用] ← [6. Git规范与CI自动化] ← [5. 静态分析与多端测试] ← [4. 编写单元测试]
```

### 第 1 步：需求分析与架构边界定义（写代码之前先定“不做什么”）
- 明确组件**单一职责**：例如 RingBuffer 只管高效安全内存存取，**绝不耦合**具体芯片（AT32/STM32）或具体 OS（FreeRTOS）。
- 明确目标平台与编译器矩阵：例如 `ISO C99`、Keil AC5/AC6、ARM-GCC、IAR、PC GCC/Clang/MSVC、C++ 兼容（`extern "C"`）。
- 明确安全红线：禁止动态内存分配（无 `malloc/free`）、禁止除零、禁止整数乘法溢出、禁止未初始化误用。

### 第 2 步：目录结构与 API 契约设计（Header-First）
标准独立 C 组件目录结构：
```text
component-name/
├── Inc/                # 公开头文件（对外契约）
├── Src/                # 核心源码（隐藏实现细节）
├── tests/              # 宿主机单元测试（覆盖正常路径 + 异常/边界路径）
├── examples/           # 可选：不同平台（Bare-metal / FreeRTOS / DMA）接入示例
├── docs/               # 设计文档、架构图
├── .github/workflows/  # GitHub Actions CI 自动化流水线
├── CMakeLists.txt      # 跨平台构建与 CTest 入口
├── .gitignore          # 忽略编译中间文件与 IDE 杂项
├── LICENSE             # 开源协议（嵌入式组件最常用 MIT 或 Apache-2.0）
└── README.md           # 门面文档（特性、快速上手、架构图、构建方法）
```

**API 设计黄金准则**：
- 统一命名空间前缀（如 `rb_` / `RB_`），避免与其他库符号冲突。
- 读写分离与 `const` 正确性（只读查询一律 `const rb_t *`）。
- 可变行为通过**依赖注入（函数指针结构体）**或**编译期裁剪宏**解耦，不硬编码全局开关。

### 第 3 步：高质量编码与编译器严苛检查
- 开启最严格编译警告并把警告当错误（Zero Warning Policy）：
  - GCC/Clang：`-std=c99 -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Werror`
  - MSVC：`/W4 /WX`
  - Keil MDK：关注每一条 Warning，绝不带着警告提交代码。
- 代码统一采用 **UTF-8（无 BOM）** 编码与统一缩进（4 空格），避免跨 Windows/Linux 乱码与 diff 污染。

### 第 4 步：编写高覆盖率单元测试（`tests/`）
写单元测试要刻意覆盖 **5 类场景**（不要只测“正常能跑”）：
1. **正常主路径**：单元素、批量、结构体、字节流。
2. **极端边界值**：`capacity == 1`、`count == 0`、正好写满、正好读空、非 2 的幂（质数容量）。
3. **回绕压力测试**：连续多轮跨越物理数组尾部的混合读写、线性块分两段读写。
4. **错误与防御测试**：`NULL` 指针、未初始化/`deinit` 后调用、`SIZE_MAX` 乘法溢出、越界 `commit` 钳位。
5. **交互与替身测试（Mock）**：如 `test_ring_buffer.c` 里的 `mock_lock`，不依赖真实 RTOS 就能验证每次加锁都严格配对解锁且 `key` 正确透传。

### 第 5 步：多维度验证（PC 主机测试 + 内存检测 + MCU 实机编译）
1. **PC 主机 CTest 运行**（验证逻辑与边界）。
2. **开启 Sanitizers（ASan + UBSan）**（验证 0 越界、0 未定义行为）。
3. **编译期裁剪组合验证**（例如验证 `RB_CFG_ENABLE_LOCK=0, RB_CFG_ENABLE_STATS=0` 依然零警告编译通过，防止 `#if` 分支藏有语法错误或未使用变量警告）。
4. **MCU 目标工具链编译**（在 Keil MDK / ARM-GCC 中编译并检查 Flash/RAM 占用，如 `.map` 文件）。

### 第 6 步：Git 提交规范与 GitHub Actions CI 自动化
#### 6.1 Conventional Commits 提交规范（清晰可读的提交历史）
格式：`<type>(<scope>): <简明描述>`
- `feat(rb): add zero-copy linear block claim/commit API`（新功能）
- `fix(rb): fix race condition in batch overwrite`（修 Bug）
- `test(rb): add wrap-around and capacity-1 unit tests`（补测试）
- `docs(readme): add FreeRTOS and DMA usage examples`（文档）
- `ci: add GitHub Actions workflow for GCC/Clang/MSVC`（CI 流水线）
- `refactor(rb): switch to double-range mirror indexing`（重构）

#### 6.2 GitHub Actions 自动化 CI（已为你写好 `.github/workflows/ci.yml`）
只要你把仓库推送到 GitHub，每次 `git push` 或提 PR，GitHub 云端服务器会自动：
- 在 **Linux** 上分别用 **GCC** 和 **Clang** 开启 `-fsanitize=address,undefined -Werror` 编译并运行全部单元测试；
- 验证最小裁剪配置（`LOCK=0, STATS=0`）是否零警告编译；
- 在 **Windows** 上用 **MSVC `/W4 /WX`** 编译并运行全部单元测试。
**哪怕你本地电脑没装 GCC，推送到 GitHub 后云端 CI 也能免费帮你做全平台体检！**

### 第 7 步：语义化版本发布（SemVer）与跨工程复用
#### 7.1 语义化版本号 `vMAJOR.MINOR.PATCH`
- `v1.0.0`：首个稳定可用版本。
- `v1.1.0`：向下兼容的新增功能（如新增一个辅助 API）。
- `v1.1.1`：向下兼容的 Bug 修复。
- `v2.0.0`：破坏性 API 变更（修改了旧函数签名）。

#### 7.2 把 `RingBuffer` 推送到独立 GitHub 仓库的具体命令步骤
1. 在 GitHub 上新建一个空仓库（例如 `embedded-ring-buffer`，勾选或后续添加 `MIT License`）。
2. 将 `Components/Utilities/RingBuffer` 复制到一个独立目录（或在独立目录初始化）：
   ```bash
   cd path/to/embedded-ring-buffer
   git init -b main
   git add .
   git commit -m "feat(rb): initial portable C99 ring buffer with zero-copy and tests"
   git remote add origin https://github.com/<你的用户名>/embedded-ring-buffer.git
   git push -u origin main
   ```
3. 打上首个正式发布标签（Release Tag）：
   ```bash
   git tag -a v1.0.0 -m "Release v1.0.0: portable C99 ring buffer"
   git push origin v1.0.0
   ```
4. 去 GitHub 仓库的 **Actions** 页面确认所有绿勾通过，再到 **Releases** 页面基于 `v1.0.0` 发布正式 Release。
5. **在日后其他工程中复用（推荐 Git Submodule 或 CMake FetchContent）**：
   - **Keil / 通用 Git 工程（推荐 Submodule）**：
     ```bash
     git submodule add https://github.com/<你的用户名>/embedded-ring-buffer.git Components/Utilities/RingBuffer
     ```
     以后任何项目升级 RingBuffer，只需一行 `git submodule update --remote`！
   - **CMake 工程**：直接 `add_subdirectory(RingBuffer)` 然后 `target_link_libraries(app PRIVATE ring_buffer)`。
