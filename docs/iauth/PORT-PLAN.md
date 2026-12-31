# iauth 移植到 UniXNU marble（iOS 27.3.1 / 24C101 / D83）— 评估与改动清单

日期：2026-12-30　范围：只做可行性评估与实施计划，尚未改动设备与仓库源码。

## 1. 目标

把 tiann/iauth v0.8.0（`5db08ac`，GPL-3.0-or-later）的 Apple Account / iCloud / App Store
兼容层移植到 UniXNU marble 的 os27 构建里，供本人和内部测试使用。

上游现状（iDroid，iOS 27.2.1 / 24B156 / iPhone14,7，已在真机验证）：

- Settings 登录 Apple Account（含 2FA）与登出、账户设置
- App Store 浏览 / 搜索 / 购买 / 下载 / 安装（Mac 兼容 universal IPA；iOS-only app 走 Configurator 回退）
- 加密 App（cryptid=1）需导入同账号的 FairPlay 授权（Apple Silicon Mac 导出的 `.fpauth`，
  或越狱 iPhone 的 16 字节 credential）后离线解密
- 三个本地 daemon：`idroid-anisetted`(127.0.0.1:6969)、`idroid-nacd`(:19836)、`idroid-fairplayd`(:6968)
- 一个 `AuthCompat.dylib`，按 `AuthCompat.plist` 白名单注入约 30 个进程
- 没有 ElleKit 时 Objective-C hooks 仍可用，但 C 函数 hooks（Keychain 属性重映射、FairPlay IPC 短路）失效

## 2. marble 现状盘点（本次读代码确认）

| 机制 | marble 现状 | 对 iauth 的意义 |
| --- | --- | --- |
| 动态库注入 | `package/runtime/MarbleUiPolicy27.c`：`native_marble_ui_dyld_policy` 放行 AMFI `ALLOW_PATH_VARS`，`native_marble_ui_environment` 返回 `DYLD_INSERT_LIBRARIES=...` | 可把 AuthCompat 加进同一机制（追加路径或扩展名单） |
| 注入名单 | `phone_ui_executable()`（/Applications、/private/var/staged_system_apps、*.app/.appex/.xpc 等）+ `appsync_executable()`（SpringBoard、installd、MobileInstallationHelperService） | 需要新增 iauth 进程名单（按可执行文件名匹配更稳） |
| 运行时 addon | `runtime.gpuaddon`（NGPUADD2）开机写入 `/private/var/ngpu/...`，再由 `MarbleMetal.c` 做 bindfs union mount | iauth 的二进制 / dylib / app / 状态目录放这里 |
| launchd | `merge_launchd_cache()` 把 `org.unixnu.*` 的 job 合并进 `/System/Library/xpc/launchd.plist` 缓存并签名 | 三个 daemon 可各加一个 `org.unixnu.iauth.*` job |
| 信任缓存 | `addon_hashes()` 自动把 addon 内 Mach-O 的 cdhash 追加进 owner trustcache | iauth 二进制自动被信任，不用另做签名材料 |
| fairplayd | 启动参数已有 `sheng-disable-jobs=com.apple.fairplayd.H2,com.apple.lskdd` | 与 iDroid 的假设一致 |
| AKS / 钥匙串 | 软件 AKS（`aks=1`、`sheng-aks=1`、`AppleKeyStoreState`） | iauth 的 Keychain hooks 可能仍需，实测确认 |
| 安装 IPA | AppSync + `unixnu-appinst` + Installer.ipa（`appsync=1`） | iAuth 导入器 app 可按普通 IPA 安装 |
| 系统版本 | iOS 27.3.1 / 24C101；daemon 分散在各 framework 内（如 `AuthKit.framework/akd`、`Accounts.framework/accountsd`、`AppStoreDaemon.framework/Support/appstored`） | 注入名单必须按 basename 或逐个真实路径匹配 |

## 3. 需要改动的地方（清单）

### 3.1 iauth 源码（本地 fork，GPL-3.0-or-later）

1. `src/jbroot.h`：marble 没有 `/var/jb` 也没有 RootHide 目录。
   把默认根改成 `/private/var/ngpu/iauth`（可用宏覆盖），并允许 `IDROID_JB_ROOT` 直接作为根路径。
2. `src/function_hooks.mm`：marble 用 `DYLD_INSERT_LIBRARIES` 在进程启动时加载，可以把 6 个 C 函数 hook
   改回 `DYLD_INTERPOSE` 段（上游注释说原本就是 DYLD_INTERPOSE）。
   备选：移植 ElleKit。先试 DYLD_INTERPOSE，工作量小很多。
3. 其余不动：`auth_compat.mm` 全部用 ObjC runtime（`method_setImplementation`），不依赖 ElleKit。

### 3.2 marble 仓库（UniXNU-marble-ios27）

1. 新增 `scripts/build_marble_iauth.py`（类比 `build_marble_wifi_userspace.py`）：
   - 调 iauth 的 `build.sh`（或直接调 xcrun 编译），产出
     `iauth/{usr/libexec, usr/lib/TweakInject, Applications, var, tmp}`；
   - 写 3 个 `org.unixnu.iauth.*.plist`（ProgramArguments 指向 `/private/var/ngpu/iauth/usr/libexec/...`，
     RunAtLoad + KeepAlive + UserName root）；
   - 输出 `report.json`（directories / files / cdhashes）。
2. `shared/source/scripts/build-boot-runtime.py`：
   - 在 appsync 之后追加 iauth 目录进 addon（`addon-add-dir.py`）；
   - launchd cache 合并时把 iauth 的 daemons 一起合并（目前 merge 在 wifi 分支里）；
   - trust cache 的 `addon_hashes()` 自动覆盖 iauth 的 Mach-O（需确认 arm64e 可执行文件通过 `codesign --verify`）。
3. `package/runtime/MarbleUiPolicy27.c`：
   - 新增 iauth 进程名单（akd、accountsd、appleaccountd、cdpd、cloudd、apsd、ind、identityservicesd、
     familycircled、mobileactivationd、appstored、installd、amsaccountsd、itunesstored、amsengagementd、
     storekitd、jetpackassetd、weatherd、Preferences、AppStore、Weather、Stocks、Music、MobileStore、
     PurpleBuddy、Setup、AuthKitUIService、AuthenticationServicesUI、AuthorizationPromptService）；
   - `dyld_policy` 对这些进程放行；`native_marble_ui_environment` 返回带 AuthCompat 的
     `DYLD_INSERT_LIBRARIES`（UI 进程保留 MarblePhoneUI 并追加）。
4. `board.toml`：新增一个开关（例如 `iauth=1` 或沿用 `payload.runtime.iauth = true`），默认关，先做候选镜像。
5. 文档：README / porting 记录、交接文档。

### 3.3 不需要改的

- 内核本身（除 dyld policy / environment 属 runtime 之外）、AppSync、Wi-Fi、蓝牙、基带。

## 4. 构建

- macos-26（x86_64 macOS 26.7.3，Xcode 26.5，iPhoneOS SDK 26.5）现在 SSH 可用。
- 已装 cmake 4.5.2（`/Users/sing/marble-ios18/opt/env/bin`）。
- 已在 `work/iauth-upstream` clone v0.8.0 并开始 `./build.sh`（默认 IOS_MIN_VER 由 SDK 主版本得到 26.0）。
  首个未知数：SDK 26.5 能否编译为 iOS 27 写的源码。
- marble 侧改动后需要重新 `./marble build`（增量）并单独 pack `runtime.gpuaddon`（独立新 Python 进程）。

## 5. 风险

1. **SDK 版本**：iauth 为 iOS 27 编写，本机 SDK 26.5；编译失败需要找 API 差异或换 SDK。
2. **私有 API 漂移**：iauth 针对 24B156 / iPhone14,7，marble 是 24C101 / D83；类名/方法若改动，hook 会静默失效。
3. **无 SEP 的钥匙串**：marble 是软件 AKS，iauth 的 akpu→cku 重映射是否足够需实测。
4. **daemon 启动**：launchd cache 合并要求 label 以 `org.unixnu.` 开头；daemon 路径/日志目录要在 Data 上可写。
5. **网络 / 证书**：anisetted 的 GSA 请求、nacd 的 Apple CDN Range 下载依赖 CFNetwork/NSURLSession 与 TLS 正常。
6. **账号风险**：非 Apple 硬件登录 iCloud 违反 Apple 条款，账号可能被锁；测试只用副账号。
7. **FairPlay**：加密 App 必须有同账号授权；x86_64 macOS VM 无法导出 `.fpauth`。
8. **GPL**：iauth 是 GPL-3.0-or-later，源码若并入仓库需要按 GPL 发布；或者保持独立 add-on 目录不入 Git。

## 6. 阶段

1. 评估（本文档）✅
2. 在 macos-26 编译 iauth 原生二进制（进行中）
3. marble 侧接入（runtime addon + launchd job + dyld 注入 + trustcache）
4. 构建新候选镜像 → RAM-only fastboot boot 测试（daemon 起没起、日志、端口）
5. 实测 Apple Account 登录 → iCloud → App Store → FairPlay

## 7. 测试注意

- 只做 `fastboot boot` RAM-only；未获明确授权不 flash / erase / format。
- 日志零 PII：不打印邮箱、密码、cookie、token、FairPlay 密钥。
- `.fpauth`、16 字节 credential、`identity.json` 等绝不入 Git / 测试包。
