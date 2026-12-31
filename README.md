# RecordBox · 随身录音盒

![RecordBox](docs/images/cover.png)

基于聆思 ARCS-Mini3、FreeRTOS 和 LVGL 8 的随身录音原型。白天离线记录，按需选一卷交给千问转写、总结。目标是能从一天的时间轴点回原话。**跨卷全天回顾尚未实现，不承诺 24 小时续航。**

[图文开发手记](docs/CSDN.md) · [录音采集](apps/recordbox/src/recorder.c) · [手机管理页](apps/recordbox/src/index.html) · [云端处理](apps/recordbox/src/cloud.c)

## 当前状态

- 本地录音：16 kHz、16 bit、单声道 WAV；默认每 10 分钟保存，手机可选 1～120 分钟。校时后按起止时间命名，旧编号文件仍可读。模拟器验证过熄屏跨卷，两卷缓冲丢包计数为 0。
- 管理：SoftAP + DHCP/DNS + HTTP，手机可管理录音、视频和熄屏设置。弹窗与 AVI 下载兼容性取决于手机浏览器。视频采用 MJPEG + PCM。
- 联网：手动网络优先，其次板载主、备用网络。管理热点与外网互斥。联网任务会尝试 NTP 校时，可请求 IP 定位和七日天气。
- 转写：整卷上传至百炼临时存储，异步模型 qwen-audio-3.1-asr-flash-filetrans，摘要模型 qwen-flash。角色编号不跨卷继承。已验证电脑端接口；板端 Wi-Fi 重连有超时，下载请求修正后仍需完整回归。联网处理和管理期间不能新开录音。

## 在原厂工程中构建

这是**应用覆盖包**，不是整套厂商 SDK。基线为 [arcs_mini](https://cloud.listenai.com/CSKG836746/arcs-sdk/public/arcs_mini.git) 的 mini-v3.3.1，提交 6d2b775a285e60890e870a6349a5dceb4183cd8b。只支持此处列出的 Mini3 流程。请准备 Git、PowerShell、原厂工具链、可写 TF 卡和匹配的 Mini3 设备。

从本仓库根目录执行；请用新目录，避免覆盖已有 SDK 改动。上游若要求登录，请先取得访问权限。

~~~powershell
$overlay = (Get-Location).Path
git clone https://cloud.listenai.com/CSKG836746/arcs-sdk/public/arcs_mini.git ../recordbox-sdk
Set-Location ../recordbox-sdk
git checkout --detach 6d2b775a285e60890e870a6349a5dceb4183cd8b
git apply --check "$overlay/patches/mini3-dhcps.patch"
git apply "$overlay/patches/mini3-dhcps.patch"
Copy-Item "$overlay/apps/recordbox" ./apps/recordbox -Recurse
./arcs-sdk/env.ps1
./tools/adb/adb.exe devices -l
~~~

确认只有目标设备在线且 product、model、device 均为 arcs_mini3。可先按下一节配置云端 Host，再编译：

~~~powershell
./build.ps1 -S ./apps/recordbox -B build-terminal -DBOARD=arcs_mini3
~~~

构建产物为 build-terminal/arcs-mini.bin。优先使用 Lisem 的 arcs-mini3 独立实例验证。仅当设备已有匹配的原厂 Boot、AP、资源和分区，且未在录音时，才考虑只刷 CP 应用。不要混用 Mini 的资源。先备份数据，电量不足时不要刷机。

~~~powershell
./tools/adb/adb.exe shell "kv set int user.disable_app_update 1"
./tools/adb/adb.exe shell "kv get int user.disable_app_update"
# 确认回读为 1 后再单独执行下一行
./adb_download.ps1 -S res/arcs-mini3 -B build-terminal app
~~~

开发固件要求该 OTA 开关为 1 才启动网络。恢复官方固件后，如需重新开启 OTA，设置为 0 并回读确认。

## 私有配置

默认 Host 为不可用的占位域名，不影响本地录音。在 SDK 工作目录的 apps/recordbox/src/cloud.local.h 内定义自己的北京地域百炼工作空间域名，只写域名，不含协议和路径：

~~~c
#define HOST "YOUR-WORKSPACE.cn-beijing.maas.aliyuncs.com"
~~~

不要在头文件写 API Key。请确保 SDK 工作目录也忽略 cloud.local.h；本仓库的忽略规则不会自动传递给另一个仓库。

通过可信本地 USB 设备 shell 在板端配置。下列均为语法占位符，不是真实凭据。kv provision 后接自己的百炼密钥；kv network 后接槽位、网络名和密码。不要在录屏、共享终端或带历史记录的命令中输入真实凭据。含空格和特殊字符的网络可先用手机页面临时配置。

~~~text
kv provision <API_KEY>
kv check
kv network 1 <PRIMARY_SSID> <PASSWORD>
kv network 2 <BACKUP_SSID> <PASSWORD>
kv network
rec status
~~~

KV 存放在设备 Flash，不等于硬件加密。不要分享 Flash 转储、日志、录音或管理二维码。使用独立的限额密钥，泄露后立即轮换。管理页是本地 HTTP，不要在不可信网络中暴露。录制和上传前须取得相关人员同意，云端服务可能计费并保留临时文件。

## 操作

亮屏单击录音，双击停止并保存；待机三击开始录像，再三击结束。熄屏后单击只唤醒。待机长按约 2 秒松手切换管理热点，按满 10 秒关机。手机连接热点后访问 http://192.168.4.1 ，提交任务后热点会关闭，结束后手动重新开启查看结果。

## 来源与范围

硬件和 SDK 参考[厂商文档](https://docs2.listenai.com/x/wgjKAyNwz)，界面参考 [WouoUI](https://github.com/RQNG/WouoUI)，[文件转写 API](https://help.aliyun.com/zh/model-studio/qwen-audio-asr-filetrans-http-api)。厂商 SDK、启动镜像与资源不在此仓库中。相关第三方代码、证书及素材遵循各自的许可条件。
