# 联想 YOGA Air 14s Q8X9 (2024款) 硬件配置清单

> **对应海外型号**：Lenovo Yoga Slim 7x (`83ED`)  
> **MTM**：`83ED004GCD`  
> **主机编号（S/N）**：`PF5EGW2A`（MO：`PFNXB4B11083`，生产日期：`2024/11/11`，输入：`20V⎓3.25A`，Dolby Atmos）  
> **来源**：联想官方支持页面与机身底壳铭牌整理

---

## 核心硬件规格

| 类别 | 项目 | 规格 |
|---|---|---|
| **CPU** | CPU 型号 | 高通骁龙 X Plus `X1P-64-100` |
| | 主频 / 最大频率 | `3.4GHz` / `3.4GHz` |
| | 缓存 | `42MB` |
| | 硬件核心数 / 虚拟线程数 | `10` / `10` |
| | 芯片组 | `QCOM Snapdragon` |
| **存储设备** | 标配内存 | `32GB(板载)`，`LPDDR5X 8448MHz` |
| | 出厂/支持最大内存 | `32GB(板载)`，板载内存，无法升级 |
| | 硬盘 | `M.2 2242 1TB` 固态硬盘 |
| | 光驱 | 无 |
| **主板接口** | USB 接口 | `USB-C (USB4) *3` |
| | 视频接口 | `USB-C` |
| | 音频接口 / 读卡器 | 无 / 无 |
| **显示屏** | 屏幕尺寸 / 比例 | `14.5英寸` / `16:10` |
| | 分辨率 | `2944x1840` |
| | 屏幕类型 | `OLED 显示屏` |
| **显卡** | 集成显卡 | `Qualcomm Adreno GPU`（共享显存，支持 DirectX 12） |
| **多媒体** | 麦克风 / 音箱 | 双麦克风 / 内置扬声器（内置声卡） |
| **电源** | 电池 / 适配器 | `4芯电池(70Wh)` / `65W USB-C口适配器` |
| **网络通信** | 有线网卡 | 无 |
| | 无线网卡 | 支持 `WiFi 7` 协议的无线网卡（高通 WCN7850） |
| | 蓝牙 | 有：集成在无线网卡上 |
| **其他** | 摄像头 | `1080P高清摄像头（人脸识别功能）` |
| | 键盘 / 指纹识别 | 背光键盘 / 无指纹 |
| | 外壳颜色 / 出厂系统 | 浅海贝 / Win11 家庭中文版 64 位 + Office 2021 家庭学生版 |

---

## 黑苹果 / Linux 适配关键对应关系

- **SoC 与内存参数**：`X1E_SOC=x1p-64-100-32g`，内核启动参数 `cpus=10`、`x1e-gpu-va-gib=7`
- **固件目录**：`/lib/firmware/qcom/x1e80100/LENOVO/83ED/`（与海外版 Yoga Slim 7x `83ED` 共用固件与 SMBIOS/ADT 适配基线）
- **三口 USB4 / DP**：`x1e-usb4=7`（对应左前、左后、右侧共 3 个 USB4 口）
- **面板参数**：`2944x1840` OLED，macOS 下可运行于 `90 Hz`（`droidvm-display-hz=90`）

---

# Lenovo Yoga Slim 7x (X1P-64-100) 从 M1 镜像部署到进入桌面：全流程故障点复盘与 CPU 差异清单

> **适用背景**：记录基于 `Snapdragon-Hackintosh`（上游主要开发/验证平台为 **X1E-78-100 12 核**）在 **Lenovo Yoga Slim 7x (`83ED`，`X1P-64-100` 10 核 32 GB)** 上，从 Apple Silicon Mac (`M1`) 构建/刷写 macOS 27.3 (`26C60`) 系统盘到最终稳定进入桌面、启用音频与常用配置的全部故障点与解决方案，便于分享与排障参考。

---

## 一、全流程故障点总览（从 M1 刷机到桌面可用）

### 阶段 1：引导与内核启动阶段（Boot / Kernel Panic）

| # | 现象 | 根因 | 解决方案 |
|---|---|---|---|
| 1 | UniXNU 启动菜单报错 `Bad Buffer Size`，无法引导 | 单个启动项 `args` 超过 UniXNU 硬性限制 **1,023 字节** | 精简 `unixnu.toml` 中对应条目的 `args`，确保 `<= 1023` 字节（如替换 `x1e-sleep-max=30` 为 `x1e-audio=3` 后为 `1016` 字节） |
| 2 | 内核 Panic：`PAC failure from kernel with IA key while branching to x8`（`x8=0`） | `xnu/osfmk/arm64/sleh.c` 中 `sleh_irq` 未检查 `cdp->interrupt_handler` 是否为空，直接空指针分支跳转 | 在 `sleh_irq` 增加 `if (__probable(cdp->interrupt_handler != NULL))` 防护；为空且 `ICC_SRE_EL1 & 1` 时清 `ICC_IGRPEN1_EL1`（`S3_0_C12_C12_7`）。**必须全量重编 `xnu`，不能开 `KC_ONLY=1`** |
| 3 | 启动卡死或异常复位（深睡/空闲路径） | `xnulinux-dvm` 提交 `5fbc13b` 在 `osfmk/arm64/cpu.c` 引入 `idle_psci_suspend=1` | 通过 `patch -R` 回退提交 `5fbc13b` 后重编内核 |
| 4 | 启动报错 `NO ANE IN ADT` | 设备树（ADT）未按 `26C60` Profile 与当前 SoC 生成，缺少 `ane,t8132` 节点 | 使用 `X1E_KC_PROFILE=26C60 ... --soc x1p-64-100-32g --addon` 重新生成 `adt-x1e.bin`（19,988 字节） |

---

### 阶段 2：GPU 初始化与桌面合成（黑屏 / 只有光标 / 刷屏循环）

| # | 现象 | 根因 | 解决方案 |
|---|---|---|---|
| 5 | 黑屏，只能看到并移动鼠标光标，无菜单栏/Dock（`Metal failed to build compute pipeline` / `COREANIMATION` 崩溃） | 镜像内使用了 `XnuCpuMetal.bundle`（仅限无 GPU 虚拟机编译期使用），不支持 WindowServer GUI 合成 | 在 M1 上用 27.3 SDK 编译 `NativeAdrenoMetalV2.bundle`（14 MB，`arm64e`）放入系统盘 `/Library/GPUBundles/`，并在启动参数启用 `x1e-native-metal=1` |
| 6 | 桌面合成异常 / WindowServer 报错 | `CAEnableFramebufferCompression`、`CAEnableIOSurfaceCompression`、`CAEnableDeepFramebuffer` 被写成了布尔 `<false/>` | 在 `com.apple.windowserver.plist` 与 `.GlobalPreferences.plist` 中必须用 `PlistBuddy -integer 0` 写入**整数 `0`**（用 `plutil -p` 确认是 `0` 而非 `false`） |
| 7 | 屏幕无限滚动 `Failed to set display type 0`、`IOMobileFramebuffer` 循环；内核日志 `[x1e-gpu] ... (fw=0 bytes)` | Linux 下 `/lib/firmware/qcom/` 默认只有 `.zst` 压缩固件（`gen70500_gmu.bin.zst`、`gen70500_sqe.fw.zst`），`build-kc-x1e.sh` 只读取未压缩文件，导致 `x1e_gmu_fw_size=0` | 解压出 `gen70500_gmu.bin`（81,312 B）和 `gen70500_sqe.fw`（77,332 B），删掉旧的 `gen70500_fw_blobs.c` 后重编 `kc-x1e.macho` |
| 8 | 卡在 `X1EBacklight: apply ...` / GPU `RBBM=0xe10007` 30 秒 `WaitFence` 超时 | 缺少机型专属 GPU ZAP 固件 `/lib/firmware/qcom/x1e80100/LENOVO/83ED/qcdxkmsuc8380.mbn`（12,088 B），导致 `x1e_zap_fw_size=0` | 从 Windows `nvme0n1p2` 的 `DriverStore`（`qcdx8380.inf_arm64_*`）提取 `qcdxkmsuc8380.mbn` 放入 `/lib/firmware/qcom/x1e80100/LENOVO/83ED/` 后重编 `kc-x1e.macho` |

---

### 阶段 3：系统盘刷写、扩容与远程登录

| # | 现象 | 根因 | 解决方案 |
|---|---|---|---|
| 9 | 刷完镜像后系统分区只有约 87.6 GiB（`94,107,000,832` B） | 直接流式写入 M1 `mac.img.native` 的 `p2` 分区大小，未扩展至目标磁盘容量 | 首次启动在启动参数临时加上 `x1e-apfs-grow=1` 自动扩容至整区（本机为 `632.4 GiB`），扩容完成后移除该参数 |
| 10 | 进系统后无法 SSH 登录 | M1 基础镜像默认未开启 `sshd` 且无个人公钥 | 在 M1 挂载系统镜像修改 `disabled.plist` 启用 `com.openssh.sshd`，并预置 `~/.ssh/authorized_keys` |

---

### 阶段 4：进入桌面后的系统配置、音频与账号问题

| # | 现象 | 根因 | 解决方案 |
|---|---|---|---|
| 11 | 新建管理员或系统设置授权弹窗永远提示密码错误；`dscl . -passwd` 报 `-14483` | Hackintosh 无苹果 SEP/SecureToken，无法通过常规接口校验/写入密码 | 离线生成 `SALTED-SHA512-PBKDF2` `ShadowHashData` + `authentication_authority` 直接写入 `/var/db/dslocal/nodes/Default/users/<user>.plist` 并重启 `opendirectoryd`；修改 `/private/var/db/auth.db` 将 `system.preferences*` 等规则的 `authenticate-user` 设为 `false` |
| 12 | 登录 Apple ID 后“部分 iCloud 数据未在同步”弹窗永远校验失败 | `AppleIDSettings` 调用 `LAContext` -> `coreauthd` -> `ACMContextCreateWithFlags` 返回 `rc=-5 (Missing ACM context)`（无 SEP 硬件导致） | Apple ID 本身已登录成功（`Accounts4.sqlite` 已激活），该步仅涉及 iCloud 钥匙串/端到端加密数据同步，无法伪造通过，点“取消”跳过即可 |
| 13 | 无任何声音输出设备、`SPAudioDataType` 为空、F1/F2/F3 音量键无效 | 1) macOS 缺少 `/private/var/firmware/qcom/x1e80100/LENOVO/83ED/` 下的 ADSP 固件；2) `unixnu.toml` 未带 `x1e-audio=3`；3) M1 镜像内 `com.apple.audio.coreaudiod` 处于 `disabled` 状态；4) 需安装 `X1EAudio.driver`（通用 `arm64 + arm64e`） | 1) 从 Windows `DriverStore`（`qcsubsys_ext_adsp8380.inf_arm64_*`）提取 `adsp_dtbs.elf`（72 KB）与 `qcadsp8380.mbn`（21 MB）放入 `/private/var/firmware/qcom/x1e80100/LENOVO/83ED/`；2) 在 `unixnu.toml` 加 `x1e-audio=3`；3) 安装 `X1EAudio.driver` 并 `launchctl enable` + `bootstrap` `com.apple.audio.coreaudiod` |
| 14 | 已知未就绪/待排查项 | 1) WCN7850 蓝牙在 macOS 下尚未驱动（影响 AirDrop 发现）；2) `x1e-vt-encoderd` 已交叉编译部署，Safari 播放 B 站仍异常的问题需后续继续抓实时日志定位 | 后续单独跟进蓝牙驱动与浏览器解码日志 |

---

## 二、哪些故障点是“开发者基于 X1E-78-100 → 本机为 X1P-64-100”导致的？

以下明确区分 **CPU/SoC 差异直接引起** 与 **全机型通用/镜像环境引起** 的故障点：

### A. 由 `X1E-78-100` (12 核) → `X1P-64-100` (10 核) 差异直接引起或触发的问题

1. **ADT 设备树与核心拓扑不匹配（`NO ANE IN ADT` / 核心数配置）**
   - **差异点**：上游默认按 12 核 `X1E-78-100`（4+4+4）生成设备树与 `cpus=12`；`X1P-64-100` 是 **10 核（4+3+3）**。
   - **影响**：构建必须显式指定 `X1E_SOC=x1p-64-100-32g`、使用 `X1E_KC_PROFILE=26C60 --addon` 生成含 `ane,t8132` 的 ADT，且启动参数必须改为 `cpus=10`，否则直接报 `NO ANE IN ADT` 或调度/频率簇异常。

2. **内核 `_sleh_irq` PAC 空指针崩溃（`x8=0`）**
   - **差异点**：在 `X1P-64-100` 的硬件启动/中断路径上触发了 `cdp->interrupt_handler == NULL` 的中断，而上游在 `X1E-78-100` 上未暴露该问题。
   - **影响**：必须修改 `sleh.c` 判空并清 `ICC_IGRPEN1_EL1`，且必须**全量重编 `xnu`**（不能只编 KC）。

3. **GPU / ZAP 固件与微码内嵌敏感度（`RBBM=0xe10007` 30s 卡死）**
   - **差异点**：`X1P-64-100` 与 `X1E-78-100` 在 GPU 规格与机型 ZAP 固件（`LENOVO/83ED/qcdxkmsuc8380.mbn`）上存在差异，若缺少本机 ZAP 或 GMU/SQE 微码未内嵌，X1P-64-100 会直接表现为 `RBBM=0xe10007` 超时卡死而无法进入桌面。

4. **`bootargs` 1,023 字节上限下的参数挤压**
   - **差异点**：在 `X1P-64-100` 上同时开启原生 GPU、USB4 3 口、显示与音频参数时，总长度极易逼近 `1023` 字节上限（`macos-usb4` 曾达 `1021` 字节），因此追加 `x1e-audio=3` 时必须移除 `x1e-sleep-max=30` 等针对 `X1E-78-100` 深睡测试的参数来腾出字节空间。

---

### B. 非 CPU 差异导致（全机型共性 / M1 镜像构建与系统特性问题）

以下问题无论 `X1E-78-100` 还是 `X1P-64-100` 都会遇到：
- **图形与固件共性**：`XnuCpuMetal.bundle` 不能用于桌面合成（需 `NativeAdrenoMetalV2.bundle`）、plist 压缩开关必须为整数 `0`、Linux `/lib/firmware/qcom/*.zst` 未解压导致 `fw=0`。
- **无 SEP 硬件共性**：`dscl -passwd` `-14483`、系统设置授权弹窗失败（需改 `auth.db`）、Apple ID 端到端加密同步弹窗报 `ACMContextCreateWithFlags rc=-5`。
- **M1 镜像打包与部署共性**：首次扩容需 `x1e-apfs-grow=1`、`sshd` 预配置、`com.apple.audio.coreaudiod` 在模板镜像中被 `disabled`、缺少 `/private/var/firmware/qcom/x1e80100/LENOVO/83ED/` ADSP 固件及 `x1e-vt-encoderd`。
