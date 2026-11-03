# GX100 → SimPro3（Windows x64，非官方实验工具）

完整说明、源码及纯测试：[tools/gx100-simpro-bridge](../../tools/gx100-simpro-bridge/)。许可见仓库 [LICENSES.md](../../LICENSES.md)；离线解压包请前往 <https://github.com/PlayerYao/simagic-notes> 查看。

1. 完整退出 SimPro3 和 GX100 原厂软件，先备份已有同名 DLL/INI。仅支持 `simpro3.exe` SHA256：
   `ce7756c8545b36fc2f061aef56d4d8f4e6ec491976c1b9a9df710604807ac5d0`。
   使用 PowerShell `Get-FileHash -Algorithm SHA256 "C:\实际安装目录\simpro3.exe"` 核对；未知版本自动透传。
2. 校验下载文件，将 `hid.dll`、`GX100Bridge.ini` 放在实际 `simpro3.exe` 同目录，不能放到 Windows 系统目录。已有其他代理 DLL 时先处理冲突，不要覆盖叠加。
3. 修改 INI 的 `GXConfigPath` 为真实、已存在的 GX100 原厂 `cfg.ini` 路径。示例 `C:\GX100\_internal\res\cfg.ini` 必须按实际修改；保持 UTF-16 LE BOM 编码。模板启用 H 校准，`AllowProbe=0` 禁止测试宿主。
4. H 校准沿用原页面开始/完成：仅连接一台 GX100、关闭原厂软件；按实际 **1→2→3→4→5→6** 挡每挡约一秒，回空挡后点完成。原 DS-8X R/2/7/8 图示不适用于 GX100，图片也不随实际位置动态变化。桥接没有 H/SQ 选择框；**SQ 校准请退出 SimPro3 后使用原厂软件**。
5. 应用参数来自原厂配置快照，H/序列补偿分别保留，AUTO 模式不改。普通 DS-8X 输出/固件命令仍被阻断；F1 身份回复和 `SeqUpBit=1` 方向映射属于实验兼容。方向相反可退出后将 `SeqUpBit` 改为 `2`。

设备没有校准备份读回/硬件 ACK。命令发完后要在普通页面检查所有挡位和释放状态，并重插复测；不承诺恢复旧校准。**活动校准中不要把关闭/重启当作取消；先按正确流程结束。**

回退：无活动校准时完整退出 SimPro3，删除本工具 DLL/INI，恢复原同名文件备份。文件回退不会恢复设备内已经写入的校准。日志在 `%LOCALAPPDATA%\GX100SimProBridge\GX100Bridge.log`，失败时退回 DLL 目录。

实测 DLL SHA256：`03a81e22c672872462360c7daa66a8f413ca183f344f36dd49b8b244706c7c0d`。包内 `SHA256SUMS` 用于核对文件完整性；不代表官方签名或硬件兼容保证。
