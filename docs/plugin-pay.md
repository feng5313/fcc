# 插件/扩展开发规范：单独收费 + 字节码发布

> 适用对象：`fcc-extension-*`（Lua 扩展）与 `fcc-plugin-*`（C++ DLL 插件）作者。
> 原则（风主钦定）：**插件/扩展自行管理付费通道，不使用 fcc 主体付费通道**。
> fcc 不参与收款、不验证授权；仅提供付费信息的**记录/查询**、**试用计时**与
> **付费入口 UI**。支付方式（收款码/爱发电/PayPal.me/激活码发放等）完全由作者
> 在自己的仓库与页面中提供。

---

## 1. 付费声明清单 `fcc_market.json`（放在仓库根目录）

```json
{
  "id": "可选，付费记录唯一ID（缺省=仓库名/扩展目录名/dll主名）",
  "name": "可选，显示名（缺省=id）",
  "paid": true,
  "price": "¥12",
  "trial_days": 30,
  "pay_url": "https://afdian.net/a/yourname 或任意收款页",
  "pay_desc": "扫码或访问上方页面付款；付款后发送订单号到 xxx@mail.com 获取激活码，在插件中输入激活即可。"
}
```

| 字段 | 说明 |
|------|------|
| `paid` | `true` 才收费；缺省或 `false` = 免费 |
| `price` | 价格展示串，随搜索结果与付费对话框原样显示 |
| `trial_days` | 声明试用天数；**小于 30 按 30 保底**（收费必须提供 1 个月试用） |
| `pay_url` | 作者自己的收款/说明页面；付费对话框 [打开付费页面] 按钮目标 |
| `pay_desc` | 付费与激活说明（TextWrapped 显示） |
| `id` | 付费记录在本机注册表中的键名；多包共用授权时各仓库填同一 id |

### 分发链路

- **搜索**：搜索结果（GitHub `fcc-plugin-*` / `fcc-extension-` 前缀）返回后，
  fcc 并发拉取各仓库 `https://raw.githubusercontent.com/<owner>/<repo>/<branch>/fcc_market.json`
  （gh-proxy 镜像兜底，不占 API 限额）。拉取失败按免费显示，列表与对话框仍会
  从已安装包读取声明补正。
- **安装**：
  - 扩展：整包落盘 `extensions/<repo>/`，清单随包自带，无需处理。
  - 插件：安装时自动从 zip 根提取清单，为每个 dll 写一份
    `plugins/<dll主名>.market.json`。

### 下载按钮行为（搜索结果）

| 状态 | 按钮 |
|------|------|
| 免费仓库 | [下载] |
| 收费且本机未付费 | **[试用]**（点击=记录试用期起点并开始下载，保底 30 天） |
| 收费且本机已付费 | [下载] |

价格以橙色 `[付费 ¥12]` 标签随搜索结果展示；RPC `market.status` 的
`search.repos[]` 带 `paid/price/trial_days/pay_url/pay_id` 字段。

## 2. 已安装列表的付费入口

- 扩展页「扩展」与「插件」列表中，收费项行尾显示状态徽章：
  - `试用剩余 N 天`（灰）＋ `[付费]` 按钮
  - `试用已过期`（红）＋ `[付费]` 按钮
  - `已付费`（绿）
- `[付费]` 弹出付费对话框：名称、价格、试用/付费状态、`pay_desc`、
  [打开付费页面]、[关闭]。
- fcc **不强制**停用过期扩展；是否限制功能由插件自行决定（查询 API 见下）。
  手动安装（URL/本地目录）的收费扩展会在列表可见时自动开始 30 天试用。

## 3. API

### 3.1 Lua 扩展：`fcc.pay.*`

```lua
-- 查询本机付费/试用状态（id 缺省 = 调用者所在扩展包名）
local st = fcc.pay.info()
-- st = { has=true, paid=false, trial_start=<FILETIME>, trial_days=30,
--        trial_left=12, expired=false, paid_at=0, data="" }
if st.expired then
  fcc.pay.open_dialog()            -- 弹出付费入口（插件可自行调用）
  -- 也可自行限制功能
end

-- 用户完成付款、你验证激活码/凭证后，记录到本机（data=凭证串，≤4096字节）
fcc.pay.record("USER-PAID-TICKET-001")

-- 本地扩展无仓库清单时，可自声明（写内存声明表，供列表/对话框展示）
fcc.pay.declare{
  id = "my.pack", paid = true, price = "¥6",
  trial_days = 30, pay_url = "https://...", pay_desc = "付款后联系作者激活",
  name = "我的收费扩展",
}
```

`id` 推导：脚本位于 `extensions/<pkg>/**` → `<pkg>`；`lua/<name>.lua` →
`<name>`；其余场景必须显式传 id。

### 3.2 C++ DLL 插件：宿主 RPC（v30+）

```cpp
// 查询（返回 JSON 静态缓冲，立即拷贝）
const char* j = host->fcc_rpc("extpay", "query", "{\"id\":\"my-plugin\"}");
// 记录已付费（作者自行验证用户凭证后调用）
host->fcc_rpc("extpay", "record", "{\"id\":\"my-plugin\",\"data\":\"ticket-001\"}");
// 弹出付费对话框
host->fcc_rpc("extpay", "dialog", "{\"id\":\"my-plugin\"}");
// 登记声明（无仓库清单时）
host->fcc_rpc("extpay", "decl", "{\"id\":\"my-plugin\",\"paid\":true,\"price\":\"¥12\",\"trial_days\":30,\"pay_url\":\"https://...\"}");
```

### 3.3 RPC 域 `extpay`（debug-server / 自动化同源）

| op | 参数 | 说明 |
|----|------|------|
| `query` | `{id}` | 付费/试用状态 |
| `record` | `{id, data}` | 记录已付费 |
| `begin_trial` | `{id, days}` | 开始试用（幂等；days<30 保底 30） |
| `dialog` | `{id}` | 弹出付费对话框 |
| `decl` | `{id, paid, price, trial_days, pay_url, pay_desc, name}` | 登记声明 |
| `list` | `{}` | 已声明 id 及状态清单 |

### 3.4 本机存储（fcc 注册表项目）

```
HKCU\Software\FlowSeeSee\ExtPay\<id>
  "v" = {"trial_start":<FILETIME>,"trial_days":30,"paid":0|1,"paid_at":<FILETIME>,"data":"..."}
  "s" = sha256(id|v|机器盐) 截断  — 手改即失效，按无记录处理（重新计 30 天试用）
  （盐在 HKCU\Software\FlowSeeSee\ExtPay\.k）
```

## 4. Lua 扩展字节码发布

fcc 内嵌 **LuaJIT 2.1.1788856981**；扩展加载链路（启动扫描、热重载、
`loadfile`/`loadstring`）均支持 LuaJIT 字节码。**只有字节码、没有源码的扩展
可正常安装与运行。**

### 4.1 编译

仓库内直接用 fcc 编译（与运行时 100% 同版本，无需自备 luajit.exe）——
`设置 → 扩展 → 插件API` 打开后用 debug-server，或任意 lua 执行入口：

```lua
-- 返回字节码字符串；给定 dstPath 同时落盘
fcc.compile("extensions/my-ext/main.lua", "extensions/my-ext/main.lua", true)
-- 第3参 strip: true=去调试信息(缺省); false=保留行号(便于线上排错, 不泄露源码)
```

命令行一键（开发树）：

```bat
build\Release\fcc.exe --debug-server --no-exit
curl -X POST http://127.0.0.1:8620/lua -d "return fcc.compile([[C:/src/my-ext/main.lua]], [[C:/src/my-ext/main.lua]])"
```

也可用同版本 LuaJIT 官方工具 `luajit -b main.lua main.lua`（输出字节码覆盖源
文件；**必须与 fcc 内嵌版本同为 LuaJIT 2.1.x**，标准 Lua 5.x 字节码不兼容）。

### 4.2 注意事项

1. **文件后缀仍是 `.lua`**（扩展扫描仅识别 `*.lua`），内容为字节码即可。
2. 字节码文件没有文本头 → `-- fcc-api: >=N` 声明无法嵌入，宿主按"未声明"
   处理（始终加载）。最低宿主版本要求请写入 `fcc_market.json` 自定义字段或
   README。
3. LuaJIT 字节码与架构/FR2 布局相关：在 x64 fcc 上编译的字节码用于 x64 fcc。
   `fcc.compile` 与运行时同进程同版本，天然匹配。
4. `strip=true` 时运行期错误无行号（`?` source），排错期建议 `strip=false`。
5. fcc 对字节码与源码同等信任（扩展本就是任意代码）；请勿加载不受信来源的
   字节码（LuaJIT 字节码加载不做沙箱校验）。

## 5. 完整发布清单示例

```
fcc-extension-mypack/
  fcc_market.json      ← 付费声明(收费必填)
  main.lua             ← 源码 或 LuaJIT 字节码
  ...
```

```json
{
  "paid": true,
  "price": "¥6",
  "trial_days": 30,
  "pay_url": "https://afdian.net/a/you",
  "pay_desc": "付款后发订单号至 you@mail.com 获取激活码；扩展弹出的对话框显示已付费即激活成功。"
}
```

扩展内查询与记录：

```lua
local st = fcc.pay.info()
if st.expired and not st.paid then
  fcc.pay.open_dialog()
  return   -- 过期未付费：停用本扩展功能
end
-- ...正常功能...
-- 用户提交激活码后（你的验证逻辑）：
-- fcc.pay.record(activatedTicket)
```
