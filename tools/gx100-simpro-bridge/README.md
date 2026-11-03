# GX100 → SimPro3 进程内兼容桥

非官方实验工具，供 Windows x64 的 GX100 在指定版本 SimPro3 中以 DS-8X 入口接入。下载包见 [downloads/gx100-simpro-bridge](../../downloads/gx100-simpro-bridge/)。源码及二进制的许可说明见仓库 [LICENSES.md](../../LICENSES.md)，不自动沿用仓库内第三方译文的许可。

## 适用范围

- 真实设备：GX100，USB VID/PID `04B0:5750`。桥接只作用于本进程中的确切 GX 路径和句柄；其他 HID 设备继续调用系统 HID。
- 宿主：`simpro3.exe`，SHA256 必须为 `ce7756c8545b36fc2f061aef56d4d8f4e6ec491976c1b9a9df710604807ac5d0`。未知版本自动透传，不启用兼容功能；不能靠改文件名绕过校验。
- 实测发布 DLL 的 SHA256：`03a81e22c672872462360c7daa66a8f413ca183f344f36dd49b8b244706c7c0d`。
- 无虚拟驱动、无服务、无自启动。DLL 仅随宿主加载。不要复制到 Windows 系统目录。

## 安装

1. 完整退出 SimPro3（包括托盘进程）及 GX100 原厂软件。先备份安装目录和现有的 `hid.dll`、`GX100Bridge.ini`；已有同名第三方代理时不要直接覆盖叠加。
2. 找到实际的 `simpro3.exe`，在 PowerShell 检查版本对应的完整哈希：

   ```powershell
   Get-FileHash -Algorithm SHA256 "C:\实际安装目录\simpro3.exe"
   ```

3. 解压下载包，把 `hid.dll` 和 `GX100Bridge.ini` 放到该 EXE 同目录。修改 INI 中的 `GXConfigPath`，指向已经存在的原厂 `cfg.ini`，例如 `C:\GX100\_internal\res\cfg.ini`。模板是带 BOM 的 UTF-16 LE，修改后保持该编码，以便中文路径可读。不要新建猜测配置。
4. 启动 SimPro3。若识别失败，先检查 EXE 哈希、DLL 位置和日志；不要尝试向设备刷 DS-8X 固件。

模板已启用 H 校准：`EnableCalibration=1`。只需要输入接入时可改为 `0`。`AllowProbe=0` 保持测试宿主关闭；`EnableSyntheticFeature=1` 启用实验性的 F1 身份回复，并不代表真实 DS-8X 固件或版本。`SeqUpBit=1` 为实验方向映射，方向相反时退出 SimPro3 后改为 `2`；这只影响输入映射，不做 SQ 校准。

日志位于 `%LOCALAPPDATA%\GX100SimProBridge\GX100Bridge.log`，创建失败时退回 DLL 同目录。日志可能包含设备路径，不要未经检查公开个人日志。

## 使用与校准

普通页面以 DS-8X 显示 H 挡、空挡、倒挡和序列方向，并按实时挡位高亮。仅在校准期间，原图固定高亮 R/2/7/8，不随实际挂挡变化；校准图不是逐挡校准完成的证据。

**桥接校准仅接管 H 挡。** 只连接一台 GX100，关闭原厂软件，在原 H 页面点击“开始”，按 GX100 的实际 **1 → 2 → 3 → 4 → 5 → 6** 挡逐一操作，每挡保持约一秒，最后回空挡，再点击原页面“完成”。若原页面仍显示 DS-8X 的 R/2/7/8 指引，不能照图把这些位置当作 GX100 的 1～6 挡。正常流程不再出现 H/SQ 选择或额外成功弹窗。

SQ 校准请使用 GX100 原厂软件；先退出 SimPro3，避免两个软件同时写设备。不要从 SimPro3 的 H 校准入口校准 SQ。

H 校准通过独立真实 GX 句柄发送原厂 H 开始、H 结束与配置应用帧。应用值来自原厂配置的快照：H 补偿和序列补偿分别保留，模式（包括 AUTO）保持原值，桥接不修改 cfg.ini。配置缺失、无效、校准期间变化、设备绑定不确定或输入失效时拒绝后续操作；未检测到运动时保留活动事务，按提示补做后再点完成。运动检查只证明出现过拨动，不自动证明六个挡位全部完成。

设备没有可用的校准备份读回或硬件确认。本工具的“完成”只表示命令传输完成，应在普通页面检查所有挡位与释放状态，并重插复测保存结果。已开始后没有恢复旧校准的承诺；不要把关闭程序、拔线或重启当作取消/回滚。活动校准中先按正确流程结束，遇到失败时根据日志重新验证或重新校准。

普通 DS-8X `WriteFile`、`SetFeature`、`SetOutputReport` 仍被阻断；桥接不会将 DS-8X 固件、升级或未知输出直接转发给 GX100。

## 回退

确认没有未结束的校准后，完整退出 SimPro3，移除本工具的 `hid.dll` 和 `GX100Bridge.ini`；若安装前已有同名文件，恢复备份。再次启动即回到原程序行为。文件回退不会还原已经写入设备的校准数据。

## 从源码构建

需要自行安装的 **Zig 0.15.2** 和 Bash；脚本不下载工具链。源码全部位于 `native/`，不依赖原厂应用、解包资源或设备日志。

```bash
ZIG=/path/to/zig-0.15.2/zig bash build.sh
ZIG=/path/to/zig-0.15.2/zig bash build-tests.sh
```

默认输出到工具目录下 `build/`，可以通过 `GXBRIDGE_BUILD_DIR` 改为其他目录。两个测试生成 Windows x64 EXE；运行需 Windows，或已启用 Windows EXE 互操作的 WSL。仅跨编译时设置 `GXBRIDGE_RUN_TESTS=0`。`ZIG_GLOBAL_CACHE_DIR`、`ZIG_LOCAL_CACHE_DIR` 也可显式指定。

`calibration_test.cpp` 仅连接纯引擎和 mock sink；`fresh_lock_test.cpp` 仅运行 Windows 线程、锁和时钟测试。两者不链接 HID 传输，不打开设备。它们验证状态机、协议帧、配置解析及锁等待时的时间戳顺序，不能替代实机校准验证。

发布包保留已实测 DLL 的原始字节，包括原编译默认配置路径；该默认值不是通用安装位置，使用时必须填写随包 INI 的 `GXConfigPath` 来覆盖它。包内源码已在独立目录重新编译并运行纯测试，但调试信息、输出名及构建路径可能改变二进制哈希，未承诺可逐字节复现发布 DLL。不会附带 PDB、原厂程序、解密材料、个人日志或提权部署脚本。
