# mu3io-io4

让音击通过 Segatools 的虚拟 IO4 使用实体 IO4 手台。DLL 通过 `mu3io` 接口把实体按键、摇杆和投币转给游戏，并把六个主按键的灯光送回手台。

## 使用

1. 将 x64 版 `mu3io-io4.dll` 放在 `segatools.ini` 旁边。SimGEKI 手台选择**原始 IO4 模式（固件模式 1）**。
2. 在现有 `segatools.ini` 对应分组中设置以下两项：

   ```ini
   [io4]
   enable=1

   [mu3io]
   path=mu3io-io4.dll
   ```

3. 用原有 Segatools 启动脚本运行。若之前在 `amdaemon.exe` 启动行添加过 `-k mu3-native-io4-fix.dll`，移除该参数，保留 `-k mu3hook.dll`。可在游戏测试菜单检查左右两组按键、侧键、菜单键、测试、服务、投币、摇杆和主键灯。

## 设备识别

插件通过 Windows Configuration Manager 枚举当前存在的 HID 接口，绕开 Segatools 对游戏 SetupAPI 枚举结果的替换。它检查设备的 `VID_0CA3&PID_0021` 和 IO4 报告（输入 `0x01`、输出 `0x10`）。接口号、集合号和产品名称均可不同。收到有效输入报告后才选用该接口。开机时未连接或游戏中拔出手台，插件会将输入归零并自动重试。连接时的投币计数作为起点，同一次投币只上报一次。

本地核对的 SDDT 1.39、1.45、1.50 随包 `mu3hook.dll` 都能加载此版本的输入接口。其中 1.50 的随包版本还会转发六个主键灯，1.39 和 1.45 的随包版本只转发输入。主键灯使用 IO4 GPIO，每个 RGB 通道只有开、关两态。机柜灯带由独立灯板驱动。

使用 `inject -d` 启动时，看到 `[mu3io-io4] physical IO4 connected` 表示已从实体手台收到 IO4 输入报告。

如果只看到 `looking for physical IO4`，请查看之后的 `[mu3io-io4] discovery:` 一行。`vidpid` 是匹配的接口数，`stage` 是枚举中走到的最远步骤。比如 `stage=first input timeout` 表示已尝试唤醒设备，仍在等待第一帧有效输入。相同结果只打印一次。

正式版记录连接、断线和写入故障。每个进程首次成功写出非零主键灯状态时打印一次 `nonzero GPIO written`。正常切灯和每 500 毫秒的灯态补发保持静默。

排查六个主键灯时，可下载 Release 中单独的 `led-trace` 诊断包，退出游戏和 amdaemon 后用包内同名 DLL 替换。启动后应看到 `GPIO trace enabled`。灯态变化时，`GPIO requested` 显示游戏请求的三个 GPIO 字节，`GPIO written` 显示 Windows 成功写出的字节。全灭为 `00 00 00`，只点亮左 A 红灯为 `80 00 00`。排查结束后换回正式版即可。

## 编译与测试

在有 CMake、Ninja 和 x64 MinGW-w64 的 Windows 环境中运行：

```powershell
cmake -S . -B build -G Ninja -DCMAKE_C_COMPILER=gcc -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

输出文件为 `build/mu3io-io4.dll`。
