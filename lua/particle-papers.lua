-- ============================================================================
-- particle-papers.lua — 纸片类别 + 报纸气动折叠
--
-- ★ 契约:
--   纸片新行为(含V形折叠)完全用本脚本实现 — 形变逻辑以注入代码snippet
--   文件持有(Windows/DX11域=HLSL, 其余平台GL域=GLSL, 见INJ_DOMAIN),
--   经 shader.set_inject 通用API运行时注入 vs_particle_mesh/cs_physics/
--   fs_particle_mesh 的 @LUA_INJECT 钩子并热编译;
--   折叠每帧在 vertex shader(GPU)执行, lua 零每帧几何计算;
--   本体零纸片逻辑(只提供通用注入API)。
--
-- 内容:
--   1. 10种纸片变体(槽位32..41): register_variant+i18n 六语言 /
--      set_params(shape mode0-5: 矩形/方形/三角切角/撕裂/揉皱/多边形…) /
--      set_pixels 程序化128×128贴图
--      废纸片×3+彩纸屑×4 形状两两各异(皱缩团块/不规则多边形/细长条/
--      三角形/方形/矩形/三角切角五边), 出生每片大小随机(cs_emit 0.55~1.5×)
--   2. NEWSPAPER_VS_DEFORM: 报纸V形折叠 vertex shader 代码(snippet持有,
--      注入 vs_type_deform 钩子) — 两翼绕脊线(muv.y=0.5)旋转+法线同步,
--      折角=user.x(SSBO每帧读; 气动状态机10Hz写)+seed每片±15%差异;
--      折态pitch锁定(V形侧对镜头两翼张开); xy投影收窄任意视角可辨
--   3. PAPER_CS_AERO: 报纸折态 compute shader 气动(snippet持有, 注入
--      cs_paper_aero 钩子) — per-particle 折角×速度 → 翻滚阻尼/阻力
--      修正(快纸片折得更稳, 与VS形变同源闭环)
--   4. 气动状态机(on_update 10Hz节流): 面板风+动压闭环 → foldF 惯性
--      (τ折0.9s/展1.3s) → set_params 连续插值(fallA/fallB 气动特性+
--      user.x 折角) — 折叠改变气动/气动改变折叠双向耦合
--   5. 热重载: watchdog 1Hz监视本文件 hash → dofile 自重载(代际号
--      _G.__PAPERS_GEN 防旧回调); 重载后幂等重提交注入(内容相同不重编)。
--      shader文件热重载与lua注入正交共存。
--
-- 品类: 报纸(气动V折) / 纸巾 / 信纸 / 废纸片×3(揉皱·撕裂·碎屑) /
--       彩纸屑×4(红·金·蓝·彩虹)
-- ============================================================================

local W, H = 128, 128

-- 确定性LCG(每次生成相同贴图, 幂等)
local function mkRng(seed)
  local s = seed or 1
  return function()
    s = (s * 1103515245 + 12345) % 2147483648
    return s / 2147483648
  end
end

-- 行拼接构建整幅贴图 pixelFn(x,y)→r,g,b
local function buildTex(pixelFn)
  local rows = {}
  for y = 0, H - 1 do
    local row = {}
    for x = 0, W - 1 do
      local r, g, b = pixelFn(x, y)
      row[#row + 1] = string.char(r, g, b, 255)
    end
    rows[#rows + 1] = table.concat(row)
  end
  return table.concat(rows)
end

local function clamp(v, lo, hi)
  if v < lo then return lo end
  if v > hi then return hi end
  return v
end

-- ── 程序化贴图生成器(每种视觉可分辨) ─────────────────────────────────────
-- 报纸文字细密化 — 行周期10px, 字符点阵13px槽, 双级亮度
-- 笔画, 双栏+中缝+页脚
local texNewspaper = function()
  local rnd = mkRng(18150)
  local noise = {}
  for i = 1, 128 * 128 do noise[i] = rnd() end
  return buildTex(function(x, y)
    if y >= 3 and y <= 10 then                             -- 报头黑条
      if x >= 14 and x <= 50 and y >= 5 and y <= 8 then
        if (x + y) % 7 < 5 then return 208, 206, 198 end   -- 反白字
      end
      local n = (x * 7 + y * 3) % 9
      return 40 + n, 40 + n, 46 + n
    end
    if y == 12 then return 150, 148, 140 end               -- 报头下细线
    if y >= 14 and y <= 16 and x >= 6 and x <= 90 then     -- 日期行
      if (x * 17 + y * 5) % 11 < 7 then return 96, 96, 100 end
    end
    if x >= 70 and x <= 122 and y >= 22 and y <= 52 then   -- 右上照片框
      if x <= 72 or x >= 120 or y <= 24 or y >= 50 then return 88, 88, 90 end
      local n = noise[y * 128 + x + 1] * 72
      return 118 + n, 116 + n, 114 + n
    end
    if y >= 20 and y <= 124 then                           -- 正文双栏密排
      local band = math.floor((y - 20) / 5)
      local inTextRow = band % 2 == 0
      if inTextRow then
        local cx = (x >= 6 and x <= 58) and x - 6 or (x >= 70 and x <= 122) and x - 70 or nil
        if cx then
          local col = math.floor(cx / 13)
          local fx = cx % 13
          if fx >= 2 and fx <= 10 then
            local h1 = (x * 61 + band * 89 + col * 47) % 13
            local h2 = (x * 29 + band * 13 + col * 7) % 5
            if h1 < 8 then
              local v = 58 + h2 * 9 + (x + band * 5) % 21
              return v, v, v + 3
            end
          elseif fx == 0 or fx == 12 then
            if (x * 31 + col * 17) % 29 < 4 then return 92, 92, 95 end
          end
        end
      end
    end
    if x >= 62 and x <= 64 and y >= 20 and y <= 124 then   -- 中缝
      if x == 63 then return 172, 170, 162 end
      return 208, 205, 197
    end
    if y >= 126 and y <= 127 then return 158, 156, 148 end -- 页脚线
    local n = noise[y * 128 + x + 1] * 7
    return 224 + n, 221 + n, 213 + n                       -- 泛黄纸底
  end)
end

local texTissue = function()
  local rnd = mkRng(18151)
  local n = {}
  for i = 1, 128 * 128 do n[i] = rnd() end
  return buildTex(function(x, y)
    local base = 250
    if (x + y * 3) % 24 < 2 then base = base - 16 end
    if (x * 2 - y) % 31 < 2 then base = base - 10 end
    base = base - math.floor(n[y * 128 + x + 1] * 8)
    return clamp(base, 0, 255), clamp(base, 0, 255), clamp(base - 2, 0, 255)
  end)
end

local texLetter = function()
  return buildTex(function(x, y)
    if x >= 16 and x <= 18 then return 212, 88, 88 end
    if y % 14 == 4 and y >= 10 then return 148, 182, 224 end
    if y >= 4 and y <= 7 and x >= 24 and x <= 88 then return 120, 130, 160 end
    return 255, 255, 251
  end)
end

local texCrumpled = function()
  local rnd = mkRng(18153)
  local n = {}
  for i = 1, 128 * 128 do n[i] = rnd() end
  return buildTex(function(x, y)
    local d = 0
    if (x + y) % 34 < 3 then d = d - 46 end
    if (x * 2 - y) % 46 < 3 then d = d - 30 end
    d = d - math.floor(n[y * 128 + x + 1] * 22)
    return clamp(172 + d, 0, 255), clamp(152 + d, 0, 255), clamp(120 + d, 0, 255)
  end)
end

local texTorn = function()
  local rnd = mkRng(18154)
  local n = {}
  for i = 1, 128 * 128 do n[i] = rnd() end
  return buildTex(function(x, y)
    local d = 0
    if (x - y * 2) % 30 < 4 then d = d - 42 end
    if x < 6 or x > 122 or y < 5 or y > 123 then d = d - 26 end
    d = d - math.floor(n[y * 128 + x + 1] * 14)
    return clamp(192 + d, 0, 255), clamp(190 + d, 0, 255), clamp(184 + d, 0, 255)
  end)
end

local texShredded = function()
  local rnd = mkRng(18155)
  return buildTex(function(x, y)
    local s = ((x * 29 + y * 17) % 97) - 48
    local v = clamp(125 + s, 0, 255)
    return v, clamp(v - 3, 0, 255), clamp(v - 6, 0, 255)
  end)
end

local texConfetti = function(r, g, b, mode)
  return buildTex(function(x, y)
    local dr, dg, db = 0, 0, 0
    if mode == "v" then
      dr, dg, db = 18 * y / H, 18 * y / H, 18 * y / H
    elseif mode == "shimmer" then
      if (x + y * 2) % 36 < 5 then dr, dg, db = 25, 22, 15 end
    end
    return clamp(r + dr, 0, 255), clamp(g + dg, 0, 255), clamp(b + db, 0, 255)
  end)
end

local texRainbow = function()
  local stops = { { 0, 255, 20, 20 }, { 40, 255, 205, 30 }, { 78, 30, 230, 70 },
                  { 100, 30, 200, 255 }, { 118, 130, 60, 255 }, { 127, 230, 40, 190 } }
  return buildTex(function(x, y)
    for i = 1, #stops - 1 do
      local a, c = stops[i], stops[i + 1]
      if x >= a[1] and x <= c[1] then
        local t = (x - a[1]) / math.max(c[1] - a[1], 1)
        local g = 14 * y / H
        return clamp(a[2] + (c[2] - a[2]) * t + g, 0, 255),
               clamp(a[3] + (c[3] - a[3]) * t + g, 0, 255),
               clamp(a[4] + (c[4] - a[4]) * t + g, 0, 255)
      end
    end
    return 230, 40, 190
  end)
end

-- ── 10种纸片定义(形状两两各异) ─────────────────────────────────────
-- shape = {mode, aspect, scale, bend}
--   mode: 0矩形(方形=aspect1/细长条=aspect≪1) 1三角切角 2撕裂边 3揉皱屑
--         4不规则多边形(径向谐波硬边, 每片不同) 5真三角形
-- fallA = {flutterMul, tumbleMul, yawSpin, swayAmp}
-- fallB = {swayHz, glide, dragMul, massMul}
local PAPERS = {
  { -- 1. 报纸: 大张宽幅 — 气动V形折叠(VS/CS注入代码见下)
    id = "newspaper", cn = "报纸", en = "Newspaper",
    tr = { ja_JP = "新聞紙", fr_FR = "Journal", de_DE = "Zeitung", es_ES = "Diario" },
    shape = { 0, 1.3, 1.55, 0.001 },
    fallA = { 0.50, 1.35, 0.05, 380 }, fallB = { 0.32, 0.30, 1.15, 1.65 },
    tex = texNewspaper },
  { -- 2. 纸巾: 轻软大弯 — 气动复用彩纸屑·蓝(大幅左右摆动), 区别:
    -- 速度减半(dragMul 1.1→2.2 阻力加倍≈终端下落速度½)+翻滚减半(0.6→0.3)
    id = "tissue", cn = "纸巾", en = "Tissue",
    tr = { ja_JP = "ティッシュ", fr_FR = "Mouchoir en papier", de_DE = "Taschentuch",
           es_ES = "Pañuelo de papel" },
    shape = { 0, 1.0, 1.15, 0.5 },
    fallA = { 0.9, 0.3, 0.2, 600 }, fallB = { 0.8, 0.0, 2.2, 0.6 },
    tex = texTissue },
  { -- 3. 信纸: 竖长平滑 — 气动复用彩纸屑·蓝(大幅左右摆动, 同速同翻滚)
    id = "letter", cn = "信纸", en = "Letter Paper",
    tr = { ja_JP = "レターペーパー", fr_FR = "Papier à lettre", de_DE = "Briefpapier",
           es_ES = "Papel de carta" },
    shape = { 0, 0.78, 1.0, 0.12 },
    fallA = { 0.9, 0.6, 0.2, 600 }, fallB = { 0.8, 0.0, 1.1, 0.6 },
    tex = texLetter },
  { -- 4. 废纸片·揉皱: 不规则多边形(皱缩团块轮廓), 快速翻滚
    id = "scrap_crumpled", cn = "废纸片·揉皱", en = "Crumpled Scrap",
    tr = { ja_JP = "くしゃくしゃの紙", fr_FR = "Morceau froissé", de_DE = "Zerknülltes Fragment",
           es_ES = "Trozo arrugado" },
    shape = { 3, 0.85, 0.80, 0.28 },
    fallA = { 1.2, 2.2, 0.1, 200 }, fallB = { 0.6, 0.0, 1.1, 0.9 },
    tex = texCrumpled },
  { -- 5. 废纸片·撕裂: 不规则多边形碎片(mode4硬边多角, 每片轮廓不同)
    id = "scrap_torn", cn = "废纸片·撕裂", en = "Torn Scrap",
    tr = { ja_JP = "破れた紙", fr_FR = "Morceau déchiré", de_DE = "Zerrissenes Fragment",
           es_ES = "Trozo rasgado" },
    shape = { 4, 0.90, 0.70, 0.12 },
    fallA = { 1.0, 2.0, 0.8, 260 }, fallB = { 0.9, 0.0, 1.05, 0.8 },
    tex = texTorn },
  { -- 6. 废纸片·碎屑: 撕裂毛边细长条(碎纸机条), 乱舞高阻缓沉
    id = "scrap_shred", cn = "废纸片·碎屑", en = "Shredded Scrap",
    tr = { ja_JP = "紙くず", fr_FR = "Papier schnipsel", de_DE = "Papierschnipsel",
           es_ES = "Trozo triturado" },
    shape = { 2, 0.20, 0.55, 0.08 },
    fallA = { 1.8, 1.2, 0.15, 320 }, fallB = { 1.4, 0.0, 1.5, 0.5 },
    tex = texShredded },
  { -- 7. 彩纸屑·红: 真三角形(mode5, 尖角每片随机歪斜), 自旋飘落
    id = "confetti_red", cn = "彩纸屑·红", en = "Confetti Red",
    tr = { ja_JP = "赤い紙吹雪", fr_FR = "Confettis rouges", de_DE = "Rotes Konfetti",
           es_ES = "Confeti rojo" },
    shape = { 5, 1.00, 0.50, 0.0 },
    fallA = { 1.0, 0.9, 1.5, 240 }, fallB = { 1.0, 0.0, 1.0, 0.7 },
    tex = function() return texConfetti(225, 45, 60, "v") end },
  { -- 8. 彩纸屑·金: 正方形(aspect1), 快速自旋闪光
    id = "confetti_gold", cn = "彩纸屑·金", en = "Confetti Gold",
    tr = { ja_JP = "金色紙吹雪", fr_FR = "Confettis dorés", de_DE = "Goldkonfetti",
           es_ES = "Confeti dorado" },
    shape = { 0, 1.00, 0.50, 0.0 },
    fallA = { 1.1, 1.0, 2.2, 280 }, fallB = { 1.3, 0.0, 1.0, 0.7 },
    tex = function() return texConfetti(250, 202, 62, "shimmer") end },
  { -- 9. 彩纸屑·蓝: 横长矩形(aspect1.5), 大幅左右摆动
    id = "confetti_blue", cn = "彩纸屑·蓝", en = "Confetti Blue",
    tr = { ja_JP = "青い紙吹雪", fr_FR = "Confettis bleus", de_DE = "Blaues Konfetti",
           es_ES = "Confeti azul" },
    shape = { 0, 1.50, 0.50, 0.04 },
    fallA = { 0.9, 0.6, 0.2, 600 }, fallB = { 0.8, 0.0, 1.1, 0.6 },
    tex = function() return texConfetti(58, 140, 235, "v") end },
  { -- 10. 彩纸屑·彩虹: 三角切角(mode1切右上角=五边形感, 避免与碎屑37细长条重复
    -- 7种形状两两不同: 皱缩团块/不规则多边形/细长条/三角形/方形/矩形/切角五边)
    id = "confetti_rainbow", cn = "彩纸屑·彩虹", en = "Confetti Rainbow",
    tr = { ja_JP = "虹色紙吹雪", fr_FR = "Confettis arc-en-ciel",
           de_DE = "Regenbogenkonfetti", es_ES = "Confeti arcoíris" },
    shape = { 1, 1.00, 0.55, 0.15 },
    fallA = { 1.5, 1.1, 1.2, 420 }, fallB = { 1.0, 0.5, 1.0, 0.65 },
    tex = texRainbow },
}

-- ── base64 编码(set_pixels用) ────────────────────────────────────────────
local B64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"
local function b64(s)
  local out, i = {}, 1
  while i <= #s do
    local a, b, c = s:byte(i), s:byte(i + 1) or 0, s:byte(i + 2) or 0
    local pad = #s - i
    local n = a * 65536 + b * 256 + c
    local e1 = B64:sub(math.floor(n / 262144) % 64 + 1, math.floor(n / 262144) % 64 + 1)
    local e2 = B64:sub(math.floor(n / 4096) % 64 + 1, math.floor(n / 4096) % 64 + 1)
    local e3 = B64:sub(math.floor(n / 64) % 64 + 1, math.floor(n / 64) % 64 + 1)
    local e4 = B64:sub(n % 64 + 1, n % 64 + 1)
    if pad == 1 then out[#out + 1] = e1 .. e2 .. e3 .. "="
    elseif pad == 0 then out[#out + 1] = e1 .. e2 .. "=="
    else out[#out + 1] = e1 .. e2 .. e3 .. e4 end
    i = i + 3
  end
  return table.concat(out)
end

-- ============================================================================
-- ★ 报纸 V形折叠 — vertex shader 注入代码 (snippet 文件持有, 注入运行)
-- ============================================================================
-- 注入代码外置为 shader 目录 snippet 文件 — <本文件所在>/../res/shaders/
-- <域>/particle/inject (开发树) 或 /../shaders/<域>/particle/inject
-- (安装版), 文件名(去扩展名)=hook名。与 --gen-shader-cache 预热共享同一份源码:
-- 预热按注入版编译缓存 + 本脚本运行时提交相同代码串 → 缓存键一致 →
-- 安装后首跑即命中缓存(免首次运行现场编译延迟)。
-- 经 fcc.rpc("shader","set_inject",{hook="vs_type_deform"}) 注入
-- vs_particle_mesh 的 @LUA_INJECT:vs_type_deform 标记行, 每帧GPU执行。
-- 作用域(vs_particle_mesh 钩子处可见变量):
--   type(uint) mpos mnor mnorTrue muv / fvidx(变体号) seed seedN /
--   pitch roll(可改, 下方通用旋转消费) / varParams SSBO / pVel
-- 折角驱动 = varParams[3*64+0*4+3].x (user通道; 气动状态机10Hz写SSBO,
-- GPU每帧读 → 折叠连续平滑, lua零每帧几何计算)。
-- 几何: 两翼绕脊线(muv.y=0.5)旋转 — y投影收窄(cos)+翼z深度(sin) = 真3D
-- 折叠任意视角可辨(bendV²纯z平移透视差仅1.2%, 多视角不可辨)。
local srcInfo = debug.getinfo(1, "S").source
local THIS_PATH = (srcInfo:sub(1, 1) == "@") and srcInfo:sub(2) or srcInfo

-- 注入语言域 = 宿主shader语言(注入体与宿主在同一次编译里拼接):
--   Windows构建=DX11 → HLSL (res/shaders/hlsl/particle/inject/*.hlsl,
--     docs/dx11-glsl2hlsl-spec.md §1; Windows版全面去OpenGL);
--   其余平台=GL → GLSL (res/shaders/glsl/particle/inject/*.glsl, 原样)。
-- 探测: LuaJIT jit.os(宿主luaL_openlibs加载jit库); package.config目录
-- 分隔符兜底(Windows='\\')。引擎loadInjectSnippets(owner="papers")预注册
-- 读同域文件 → 幂等零churn。两域文件在仓库并存, 禁止按"文件存在"跨域
-- 回退 — 错误语言注入=宿主编译失败(部署错误必须暴露, 不静默吞)。
local INJ_DOMAIN = "glsl"
if (jit and jit.os == "Windows")
   or (package and package.config and package.config:sub(1, 1) == "\\") then
  INJ_DOMAIN = "hlsl"
end
local INJ_EXT = "." .. INJ_DOMAIN

-- snippet 目录定位 + 读取 (fcc.read_file/file_exists 走宽字符路径且带
-- fpk VFS 回退 — 安装版 shaders 打包在 fpk/res.fpk 内, 物理目录不存在,
-- 相对资源路径 res/... 由 hostVfs 兜底命中包内文件)
local SNIPPET_NAMES = { "vs_type_deform", "cs_paper_aero", "fs_paper_color" }
local function injectDir()
  local d = THIS_PATH:match("^(.*)[\\/]") or "."
  local cands = {
    d .. "/../res/shaders/" .. INJ_DOMAIN .. "/particle/inject", -- 开发树: <repo>/lua -> res/
    d .. "/../shaders/" .. INJ_DOMAIN .. "/particle/inject",     -- 安装版物理: <安装>/lua -> shaders/
    "res/shaders/" .. INJ_DOMAIN .. "/particle/inject",          -- 安装版fpk: 资源VFS虚拟路径
                                                                 -- (与gen预热loadInjectSnippets
                                                                 -- 读同一份源 → 组合/hash一致)
  }
  for _, c in ipairs(cands) do
    if fcc.file_exists(c .. "/" .. SNIPPET_NAMES[1] .. INJ_EXT) then return c end
  end
  return nil
end
local function loadSnippet(name)
  local dir = injectDir()
  if not dir then return nil end
  return fcc.read_file(dir .. "/" .. name .. INJ_EXT)
end

local NEWSPAPER_VS_DEFORM = loadSnippet("vs_type_deform")

-- ★ 报纸折态 compute shader 气动(纯GPU): foldC(折叠状态真值)直接驱动 —
--   气动不用坠速间接推断(spdN在速度未起时气动修正不生效), 与VS完全
--   同源的foldC直接缩放气动参数 = 真"折叠/展开→气动变化":
--   折起→翻滚骤停+低阻疾坠+滑翔关闭; 展开→全量恢复自然乱舞缓降。
--   CS每帧本就执行注入代码 = 气动联动在GPU, lua零参与。
-- 内容外置 inject/cs_paper_aero.{hlsl|glsl} (随INJ_DOMAIN, 与预热共享源码)。
local PAPER_CS_AERO = loadSnippet("cs_paper_aero")

-- ★ 彩纸屑随机色 FS 注入(纯lua; 未指定自定义颜色时每片出生随机):
--   fs_particle_mesh 通用分支 @LUA_INJECT:fs_paper_color 标记行(本体仅标记)。
--   hue=-1哨兵(未指定色)→vAtlasColor=1直通贴图色路径; 红38/金39/蓝40按
--   vSeed每片固定随机色相旋转(出生即定, 一生不变, HSL转HSV域); 彩虹41
--   保持渐变语义; vAtlasColor=0(用户指定色)不进本分支(自定义色优先)
-- 内容外置 inject/fs_paper_color.{hlsl|glsl} (随INJ_DOMAIN, 与预热共享源码)。
local PAPER_FS_COLOR = loadSnippet("fs_paper_color")

-- 提交全部 shader 注入(幂等: 内容相同注入代数不变不重编)
-- snippet文件缺失时code=nil → rpc端code缺省=清除该hook(恢复标记行)
-- + 本侧打印缺失警告(部署错误必须暴露, 不静默吞)。
local function submitShaders()
  local items = {
    { hook = "vs_type_deform", code = NEWSPAPER_VS_DEFORM },
    { hook = "cs_paper_aero",  code = PAPER_CS_AERO },
    { hook = "fs_paper_color", code = PAPER_FS_COLOR },
  }
  local oks, gens = {}, {}
  for k, it in ipairs(items) do
    if it.code == nil then
      print("[papers] 警告: snippet缺失 " .. it.hook ..
            INJ_EXT .. " (inject目录定位失败) — 该注入跳过")
      oks[k] = false
      gens[k] = "?"
    else
      local r = fcc.rpc("shader", "set_inject", { hook = it.hook, code = it.code,
        -- 属主槽位 — 与鱼缸扩展(同hook)互不覆盖, 各自独立拼接
        id = "papers" })
      oks[k] = type(r) == "table" and r.ok == true
      gens[k] = (r and r.gen) and r.gen or "?"
    end
  end
  print("[papers] shader注入: vs_type_deform=" .. tostring(oks[1]) ..
        " cs_paper_aero=" .. tostring(oks[2]) ..
        " fs_paper_color=" .. tostring(oks[3]) ..
        " (gen=" .. tostring(gens[1]) .. "/" ..
        tostring(gens[2]) .. "/" .. tostring(gens[3]) .. ")")
  return oks[1] and oks[2] and oks[3]
end

-- ── 报纸气动状态机(低频参数驱动; 折叠形变在VS) ─────────────────────
-- THIS_PATH 已在 snippet 加载段定义(injectDir 依赖它)
local function fileSig(path)
  local f = io.open(path, "rb")
  if not f then return nil end
  local data = f:read("*a")
  f:close()
  local h = 5381
  for i = 1, #data do h = (h * 33 + data:byte(i)) % 4294967296 end
  return h
end

-- snippet文件hash(fcc.read_file宽字符路径, Unicode安全) — watchdog
-- 并入监视: 编辑inject/下snippet(当前域) → 重载本脚本 → 重新读取+提交注入+热编译
local function snippetsSig()
  local dir = injectDir()
  if not dir then return "" end
  local parts = {}
  for _, n in ipairs(SNIPPET_NAMES) do
    local d = fcc.read_file(dir .. "/" .. n .. INJ_EXT)
    if d then
      local h = 5381
      for i = 1, #d do h = (h * 33 + d:byte(i)) % 4294967296 end
      parts[#parts + 1] = tostring(h)
    else
      parts[#parts + 1] = "?"
    end
  end
  return table.concat(parts, "|")
end


-- ── 热重载watchdog: 文件热更新必需 — 唯一常驻回调, 0.5Hz
-- 双稳确认仅读文件hash(禁止每帧做实际工作的lua — 折叠/气动已
-- 全部GPU化, watchdog仅服务热更新能力)
if not _G.__PAPERS_WD then
  _G.__PAPERS_WD = true
  local wdSig = tostring(fileSig(THIS_PATH)) .. "|" .. snippetsSig()
  fcc.on_update(function(t)
    if not _G.__PAPERS_WD then return end
    if math.floor(t * 2) % 2 ~= 0 then return end    -- 0.5Hz
    local sig = tostring(fileSig(THIS_PATH)) .. "|" .. snippetsSig()
    if sig ~= wdSig then
      local sig2 = tostring(fileSig(THIS_PATH)) .. "|" .. snippetsSig()  -- 双稳确认(消copy中间态)
      if sig2 == sig then
        wdSig = sig
        print("[papers] watchdog: 检测到脚本/snippet修改, 热重载...")
        if not pcall(dofile, THIS_PATH) then
          print("[papers] watchdog: 热重载失败(下周期自愈重试)")
        end
      end
    end
  end)
end

-- ── 应用: 注册全部变体 + 提交shader注入(幂等; 未就绪返回false重试) ────────
local texCache = {}
local function applyOnce()
  -- shader注入不依赖粒子就绪(shaderMgr全局; 冷启动早于GL=注入先于首编译)
  submitShaders()
  local info = fcc.rpc("particle", "info")
  if not info or info.ready ~= true then return false end
  for i, d in ipairs(PAPERS) do
    local v = i - 1   -- 覆盖内置槽位 32+v
    fcc.rpc("particle", "register_variant", {
      type = 3, slot = 32 + v, id = d.id, cn = d.cn, en = d.en,
      translations = d.tr })
    fcc.rpc("particle", "set_params", {
      type = 3, variant = v,
      shape = d.shape, fallA = d.fallA, fallB = d.fallB })
    if not texCache[v] then texCache[v] = d.tex() end
    local ok = fcc.rpc("particle", "set_pixels", {
      type = 3, variant = v, w = W, h = H, pixels_b64 = b64(texCache[v]) })
    if not ok or ok.ok ~= true then
      print("[papers] set_pixels v" .. v .. " 失败: " ..
            tostring(ok and ok.error or "rpc无效"))
      return false
    end
  end
  return true
end

math.randomseed((os.time() % 100000) + 1822)
local gen = (_G.__PAPERS_GEN or 0) + 1         -- 代际号: 热重载后旧回调自杀
_G.__PAPERS_GEN = gen

local applied = applyOnce()
if applied then
  print("[papers] v14 彩纸屑随机色(fs注入)+占比修复: 注入完成(lua运行期零参与)")
else
  print("[papers] 粒子系统未就绪, 等待重试...")
  local attempts = 0
  fcc.on_update(function()
    if _G.__PAPERS_GEN ~= gen then return end
    if applied then return end
    attempts = attempts + 1
    if attempts > 200 then return end
    local ok, err = pcall(applyOnce)
    if ok and err then
      applied = true
      print("[papers] v14 随机色+占比修复(延迟就绪): 变体+注入完成")
    elseif not ok and attempts == 200 then
      print("[papers] 注册重试达上限放弃: " .. tostring(err))
    end
  end)
end

return true
