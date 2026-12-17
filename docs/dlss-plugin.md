# DLSS/DLAA 插件 (fcc_dlss_plugin.dll)

NVIDIA DLSS AI 抗锯齿/超分独立插件 (#2100)。找到用户自备的 `dlss.dll`
(NVIDIA NGX 生产库) 时自动激活 **DLAA 模式**(输入=输出分辨率, 纯 AI
抗锯齿+细节增强), 替代内置 FXAA; 找不到时常驻不激活, 内置 FXAA 兜底,
对默认观感零影响(opt-in)。

## 硬件/软件要求

- NVIDIA RTX GPU (Tensor Core)
- GeForce 驱动 471.41+ (NGX 运行时随驱动分发)
- `dlss.dll` (NGX 生产库, 版本 2.x/3.x 均可)

## 获取 dlss.dll

NVIDIA 许可**禁止再分发** dlss.dll, 需自备:

1. **NVIDIA 开发者注册**(免费): https://developer.nvidia.com/dlss-getting-started
   — 下载 NGX SDK, 取其中 `dlss.dll`
2. 已安装的支持 DLSS 的游戏目录内(版本常更新, 但游戏许可通常限本机使用)

放置位置(任一, 探测顺序):

- `FanSeeSee.exe` 同目录的 `dlss.dll`
- `FanSeeSee.exe 同目录\plugins\dlss.dll`

## AppID 签名(必需)

NGX 生产库要求应用在 NVIDIA 白名单(AppID)。无有效 AppID 时驱动会
拒绝 `CreateFeature`, 插件报错并回退 FXAA。

注册 NVIDIA 开发者账号后免费获得 AppID(数字), 配置方式(二选一):

- fcc.json: `"window": { "dlssAppId": 1234567890 }`
- 环境变量: `FCC_DLSS_APPID=1234567890` (config 优先)

## 激活流程(全自动)

启动时插件依次: 探测 dlss.dll → 加载 → `NGX_D3D11_Init` →
`CreateFeature(DLAA)` → 注册 v39 upscaler 回调 → Present 路径
sceneTex→backbuffer 每帧 AI 处理(FXAA 自动旁路)。激活成功弹 toast。

运动矢量: 传入全零纹理(静态壁纸内容=零运动=物理正确), 不抖动 jitter。

## RPC 调试接口 (debug-server)

```
curl http://127.0.0.1:8620/rpc/dlss/status          # 状态/失败原因
curl -X POST http://127.0.0.1:8620/rpc/dlss/set_sharpness -d "{\"value\":0.5}"
curl -X POST http://127.0.0.1:8620/rpc/dlss/off     # 回退内置 FXAA
curl -X POST http://127.0.0.1:8620/rpc/dlss/on      # 重新启用
```

`status` 返回示例(无 dll 机器):
`{"active":false,"status":"未找到 dlss.dll — 放到 FanSeeSee.exe 目录或 plugins 目录 (来源: 支持 DLSS 的游戏目录 / NVIDIA NGX SDK)","sharpness":0.00}`

## 故障排查

| status 文本 | 原因 | 处理 |
|---|---|---|
| 未找到 dlss.dll | 探测路径无 dll | 按"获取"放置 |
| dlss.dll 导出缺失 | 非 NGX 生产库 | 换官方来源 dll |
| 无 D3D11 设备 | DX11 渲染未启用 | 检查 fcc 构建 (FCC_USE_DX11=ON) |
| NGX Init 失败 (0x…) | 非 RTX / 驱动过旧 / AppID 非法 | 升级驱动, 核对 AppID |
| CreateFeature(DLAA) 失败 (0x…) | AppID 未签名本应用 | 向 NVIDIA 注册应用 |

驱动侧偶发失败(显存整理期等)时单帧自动回退 FXAA, 不禁用插件。

## 分发

本插件随 fcc 安装包分发(plugins/fcc_dlss_plugin.dll), 无 dll 时零开销。
独立分发见扩展市场: 搜索 `fcc-dlss-plugin`。
