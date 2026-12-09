# BF1 Pro Bot

完全独立的 Battlefield 1 Bot AI 底座工程（HAL + 钩子引擎 + 多 Bot 性能 LOD/射线缓存 + HPA\* 分层寻路 + NavGrid 导出），零旧项目源码/脚本耦合，可直接独立开发与建仓。

## 目录结构

```text
bf1_pro_bot/
├── include/
│   ├── bf1_hal_types.h      # 基础类型、EIA 动作哈希、快照结构体、ModOffsets
│   ├── bf1_engine_rva.h     # 跨版本不变的 bf1.exe 原生函数/单例/VTable/TypeInfo RVA
│   ├── bf1_hook_engine.h    # x64 rel32 中继钩子引擎
│   ├── bf1_hal.h            # 统一 C 接口抽象与事件回调表 Bf1HookCallbacks
│   ├── bf1_config.h         # bf1_pro_bot.ini 配置接口
│   ├── bf1_perf_lod.h       # 后台士兵快照 + 3 档自适应 LOD + 4096 槽分片射线缓存
│   ├── bf1_nav_dump.h       # 后台一次性 NavGrid 导出（BF1NDMP1）
│   ├── bf1_hpa_nav.h        # HPA* 分层寻路集成接口与动态热力图 API
│   └── hpa_nav_core.h       # 纯 C11 HPA* + 2.5D String-Pulling + Clearance 寻路核心
├── src/
│   ├── bf1_hook_engine.c    # 中继钩子实现（原子安装、看门狗校验、卸载恢复）
│   ├── bf1_hal.c            # HAL 实现与 v0.3 / mod2 版本自动识别
│   ├── bf1_config.c         # INI 配置加载
│   ├── bf1_perf_lod.c       # 多 Bot 性能底座（全部通过 bf1_hal 交互）
│   ├── bf1_nav_dump.c       # 后台 NavGrid 导出
│   ├── bf1_hpa_nav.c        # HPA* 异步索引构建与 0x120e0 求解接入
│   └── dinput8_proxy.c      # 独立 dinput8.dll 入口与 bf1_ai_on_attach/detach 扩展点
├── docs/
│   └── INTERFACE_REFERENCE.md  # 反编译全量接口清单
├── tests/
│   └── test_hal_abstraction.c  # HAL / 钩子 / 射线缓存 / HPA* 单元测试
├── bf1_pro_bot.ini          # 默认运行配置模板
├── dinput8.def
├── build.ps1
└── .gitignore
```

## 构建与测试

依赖：MSYS2 `ucrt64` `gcc`（默认 `C:\msys64\ucrt64\bin\gcc.exe`）。

```powershell
# 编译 build\dinput8.dll 与静态库 build\libbf1probot.a，并运行全部单元测试
powershell -ExecutionPolicy Bypass -File .\build.ps1 -Test
```

产物校验：
- `build\dinput8.dll`：仅依赖 `KERNEL32.dll` 与 `ucrtbase.dll`，完整导出 `@1..@6`。
- `build\libbf1probot.a`：包含 HAL + 钩子 + 性能底座 + HPA\* 寻路的可复用静态库。

## 挂载上层新 AI 模块

无需修改 `dinput8_proxy.c`，在自己的模块中实现以下两个弱符号入口即可自动接入生命周期，并通过 `bf1_hal.h` / `bf1_perf_lod.h` / `bf1_hpa_nav.h` 读写快照、热力图与引擎接口：

```c
#include "bf1_hal.h"
#include "bf1_perf_lod.h"
#include "bf1_hpa_nav.h"

void bf1_ai_on_attach(void) {
  // HAL、后台快照线程与 HPA* 寻路底座已就绪
}

void bf1_ai_on_detach(void) {
  // 进程退出清理
}
```
