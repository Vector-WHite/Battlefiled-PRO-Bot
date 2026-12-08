# BF1BOT HPA* 寻路重置 & 多 Bot 性能优化插件（Overlay Addon）

本项目是基于上游 Hook 项目 **`bf1_bot-Optimize-0.5.21`** 的**增量覆盖插件**：你只需先下载原版 Hook 项目，再下载本插件覆盖并调用原项目的 `proxy/build.ps1` 构建，即可编译出包含全新 HPA\* 底层寻路与 253 人性能优化的 `dinput8.dll`。

> 本仓库仅包含新增与改动的文件，不重新分发原版 Hook 项目与游戏本体文件。

---

## 核心特性

- **HPA\* 分层导航图**：后台线程自动构建 2.5D 6 层 `32×32` Chunk + Portal 抽象图，彻底解决大地图（如法欧堡 `624×700`）撞穿 60,000 节点预算罚站问题，平均单次寻路 `< 0.2 ms`。
- **室内外双网格常驻 & 原生过滤全接入**：4 槽多网格缓存（室外主网格 + 室内精细子网格互不踢出）、完整接入原生门洞/楼梯特殊连接表、原生墙体/锁闭门洞边过滤与动态障碍排除圆柱，多目标选门洞改为精确 Dijkstra。
- **2.5D 视线拉直 & 防高墙卡翻越**：非对称上下高度限制（向上步行 `≤1.35m`、向上翻越 `≤2.05m`，`climb_penalty=8.0`），避免 Bot 在 2.5m+ 石墙下硬翻。
- **8m 经验走廊（`TrailGrid`）+ 玩家高价值路线**：
  - 实走顺畅格自动微幅加权（`+0.08`），有效交火存活 `≥2.5s` 强化整条进攻走廊（`+0.35`）；
  - **本地玩家走过的路线自动记为高价值走廊**（`+0.55 / +0.35`），友军 Bot 会主动顺着你的侧翼/真拱门跟进；
  - 连续 `≥30s` 无交火的边缘发呆绕路自动抑制（`-0.28`），安全封顶 `[0.65×, 1.45×]` 绝不导致折返。
- **多 Bot 性能升级（`perf_lod.inc` v2）**：三档自适应距离索敌 LOD + 4096 槽 16 路分片射线缓存 + 后台 100ms 士兵快照线程，配合 `prefer_vcache_or_pcores=all` 可大幅提升 128～253 人满员帧率。
- **战局寻路/态势可视化工具**：附带 `overlay/tools/hpa_nav_replay.py`，开启 `hpa_nav_trace=1` 后可生成交互式 HTML5 回放（含双方防线、进攻主力箭头、高烈度区、HOT 热区与 8m 经验走廊）。

---

## 使用方法（3 步开玩）

### 前置准备
1. 下载原版 Hook 项目 **`bf1_bot-Optimize-0.5.21`** 并解压到本地（例如 `C:\BF1\bf1_bot-Optimize-0.5.21`）。
2. 安装编译环境：
   - [MSYS2](https://www.msys2.org/)（在 UCRT64 终端执行 `pacman -S mingw-w64-ucrt-x86_64-gcc`）
   - Python 3（已加入系统 `PATH`）

### 一键覆盖并构建
在本插件目录下打开 PowerShell 运行：

```powershell
# 方式 1：覆盖到原 Hook 项目并自动编译 dinput8.dll
powershell -ExecutionPolicy Bypass -File .\apply_and_build.ps1 -HookDir "C:\BF1\bf1_bot-Optimize-0.5.21"

# 方式 2：覆盖 + 编译 + 直接部署到战地 1 游戏目录
powershell -ExecutionPolicy Bypass -File .\apply_and_build.ps1 -HookDir "C:\BF1\bf1_bot-Optimize-0.5.21" -GameDir "G:\bf\Battlefield 1"
```

> **手动方式**：也可以直接把本仓库 `overlay\` 下的 `proxy\`、`patches\`、`tools\` 三个文件夹复制到原 Hook 项目根目录覆盖，再运行原项目的 `proxy\build.ps1`。

### 一键还原原版 Hook 项目
脚本首次覆盖时会自动把原版被修改的文件备份到 `<HookDir>\.hpa_addon_backup\`，随时可一键还原：

```powershell
powershell -ExecutionPolicy Bypass -File .\apply_and_build.ps1 -HookDir "C:\BF1\bf1_bot-Optimize-0.5.21" -Restore
```

---

## 配置项说明（`bf1bot_tweaks.ini` `[performance]`）

所有新增功能均已内置合理默认值，直接开玩即可；如需微调或 A/B 对照，可在游戏目录的 `bf1bot_tweaks.ini` `[performance]` 下修改：

```ini
[performance]
enable_multibot_lod=1       ; 多 Bot 自适应 LOD + 4096 槽射线缓存
prefer_vcache_or_pcores=all ; 128~253 人建议设为 all 释放全部 CPU 核心
enable_hpa_nav=1            ; 1=启用 HPA* 分层寻路，0=回退原版 A*
hpa_nav_smoothing=1         ; 2.5D 视线拉直平滑
hpa_nav_crowd_spread=1      ; 友军轻度拥挤分流
hpa_nav_trail=1             ; 8m 经验走廊 + 玩家高价值路线 + 长时间无交火抑制
hpa_nav_hot=1               ; 实时 HOT 热区与双方防线/主攻态势统计（纯观测，不扣分）
enable_foot_avoidance=1     ; 步兵局部避障与卡死恢复

; 开发者可视化开关（默认关闭，不占硬盘）
hpa_nav_trace=0             ; 改为 1 后对局生成 hpa_nav_trace.jsonl
hpa_nav_hot_log_ms=2000     ; 态势/热区/走廊采样间隔（ms）
dump_navgrid=0              ; 改为 1 后自动导出 navdump_*.bin
```

---

## 致谢

- 上游 Hook 代理框架：`bf1_bot-Optimize-0.5.21`
- 底层离线 Bot 模组：`BF1BOT_3779779 Pre-Alpha v0.3`
