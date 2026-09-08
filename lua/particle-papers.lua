-- ============================================================================
-- particle-papers.lua — #1815(风主) 纸片粒子类别重构
--                        #8445(风主) 报纸细密纹理+气动展开/折叠(纯Lua)
--
-- 内容: 10种纸片变体(覆盖内置10槽位 32..41), 每种:
--   1. register_variant: 重新命名 + i18n六语言(zh=cn/en/ja_JP/fr_FR/de_DE/es_ES)
--      → 粒子面板"模型分类"滑条即时显示翻译名(#8437面板联动)
--   2. set_params: 每变体Shader外形shape(mode,aspect,scale,bend) +
--      独特飘落行为 fallA(flutterMul,tumbleMul,yawSpin,swayAmp) /
--      fallB(swayHz,glide,dragMul,massMul) — vs_particle_mesh/cs_physics
--      从variantParams SSBO实时读取, 每种飘落姿态不同
--   3. set_pixels: 纯Lua程序化128x128 RGBA贴图(异步上传atlas槽位)
--
-- #8445 报纸气动折叠(纯Lua, 本体仅用通用API):
--   4. 折叠形变=shape.bend连续通道(VS每帧读SSBO: mpos.z+=bendV²·bend 纵向
--      拱折) — 平面尺寸恒定(折叠绝不缩水), 60fps连续平滑无关键帧跳变;
--      不提交mesh(保持C++原生paper quad)
--   5. 气动状态机(on_update常驻): 面板风实时锚定(viewer.currentSource→
--      .fcc_cache/{name}.fcc.json→纸片发射器windStrength, 2s轮询) + 动压
--      闭环(vTerm∝1/√drag) → 折叠foldF惯性跟随(τ1.1s) → set_params连续
--      插值(展开=大面滑翔慢摆 glide0.30/drag1.15/sway380/bend0.20;
--      折叠=低阻快坠打转 drag0.28/sway60/bend0.95) — 双向耦合: 折叠→
--      drag↓→坠速↑→动压↑自持; 风停→展开→高阻→慢飘(因果画面可见)
--   6. 自热重载(#8448): 1Hz监视本文件内容hash→dofile自重载, 代际号
--      _G.__PAPERS_GEN防旧回调(on_update注册累积无注销), 无需重启fcc
--
-- 品类: 报纸(气动折叠) / 纸巾 / 信纸 / 废纸片×3(揉皱·撕裂·碎屑) /
--       彩纸屑×4(红·金·蓝·彩虹)
--
-- 幂等: 重复执行覆盖同槽位(值更新); 粒子系统未就绪时(冷启动自动加载早于GL)
--       经 on_update 重试直到成功(贴图管理器就绪)。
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
-- #8445(风主): 报纸文字细密化 — 行周期16→10px(行数+60%), 字符点阵周期13px
-- 内部再分两级亮度(笔画断续感), 双栏+中缝线+页脚线, 视觉密度≈旧版2.2倍
local texNewspaper = function()
  local rnd = mkRng(18150)
  local noise = {}
  for i = 1, 128 * 128 do noise[i] = rnd() end
  return buildTex(function(x, y)
    -- 报头黑条 + 反白报名点缀
    if y >= 3 and y <= 10 then
      if x >= 14 and x <= 50 and y >= 5 and y <= 8 then
        if (x + y) % 7 < 5 then return 208, 206, 198 end   -- 反白字
      end
      local n = (x * 7 + y * 3) % 9
      return 40 + n, 40 + n, 46 + n
    end
    if y == 12 then return 150, 148, 140 end                 -- 报头下细线
    if y >= 14 and y <= 16 and x >= 6 and x <= 90 then       -- 日期行(小字)
      if (x * 17 + y * 5) % 11 < 7 then return 96, 96, 100 end
    end
    -- 右上照片框 (y22-52, 右栏)
    if x >= 70 and x <= 122 and y >= 22 and y <= 52 then
      if x <= 72 or x >= 120 or y <= 24 or y >= 50 then return 88, 88, 90 end
      local n = noise[y * 128 + x + 1] * 72
      return 118 + n, 116 + n, 114 + n
    end
    -- 正文: 双栏密排文字 (行周期10px: 5px文字带+5px行距)
    if y >= 20 and y <= 124 then
      local band = math.floor((y - 20) / 5)
      local inTextRow = band % 2 == 0
      if inTextRow then
        local cx = (x >= 6 and x <= 58) and x - 6 or (x >= 70 and x <= 122) and x - 70 or nil
        if cx then
          local col = math.floor(cx / 13)                   -- 13px字符槽
          local fx = cx % 13                                 -- 槽内相位
          if fx >= 2 and fx <= 10 then                       -- 字符主体(首尾留空)
            local h1 = (x * 61 + band * 89 + col * 47) % 13
            local h2 = (x * 29 + band * 13 + col * 7) % 5
            if h1 < 8 then
              local v = 58 + h2 * 9 + (x + band * 5) % 21   -- 两级亮度笔画
              return v, v, v + 3
            end
          elseif fx == 0 or fx == 12 then                    -- 字间隙淡点(标点感)
            if (x * 31 + col * 17) % 29 < 4 then return 92, 92, 95 end
          end
        end
      end
    end
    if x >= 62 and x <= 64 and y >= 20 and y <= 124 then     -- 中缝细竖线
      if x == 63 then return 172, 170, 162 end
      return 208, 205, 197
    end
    if y >= 126 and y <= 127 then return 158, 156, 148 end   -- 页脚线
    local n = noise[y * 128 + x + 1] * 7
    return 224 + n, 221 + n, 213 + n                         -- 泛黄纸底
  end)
end

local texTissue = function()
  local rnd = mkRng(18151)
  local n = {}
  for i = 1, 128 * 128 do n[i] = rnd() end
  return buildTex(function(x, y)
    local base = 250
    if (x + y * 3) % 24 < 2 then base = base - 16 end       -- 横向皱纹
    if (x * 2 - y) % 31 < 2 then base = base - 10 end       -- 斜向皱纹
    base = base - math.floor(n[y * 128 + x + 1] * 8) -- 柔噪
    return clamp(base, 0, 255), clamp(base, 0, 255), clamp(base - 2, 0, 255)
  end)
end

local texLetter = function()
  return buildTex(function(x, y)
    if x >= 16 and x <= 18 then return 212, 88, 88 end       -- 左侧红色装订线
    if y % 14 == 4 and y >= 10 then return 148, 182, 224 end -- 淡蓝横线
    if y >= 4 and y <= 7 and x >= 24 and x <= 88 then return 120, 130, 160 end -- 日期行
    return 255, 255, 251
  end)
end

local texCrumpled = function()
  local rnd = mkRng(18153)
  local n = {}
  for i = 1, 128 * 128 do n[i] = rnd() end
  return buildTex(function(x, y)
    local d = 0
    if (x + y) % 34 < 3 then d = d - 46 end                  -- 主折痕(对角)
    if (x * 2 - y) % 46 < 3 then d = d - 30 end              -- 次折痕
    d = d - math.floor(n[y * 128 + x + 1] * 22)       -- 揉皱噪声
    return clamp(172 + d, 0, 255), clamp(152 + d, 0, 255), clamp(120 + d, 0, 255)
  end)
end

local texTorn = function()
  local rnd = mkRng(18154)
  local n = {}
  for i = 1, 128 * 128 do n[i] = rnd() end
  return buildTex(function(x, y)
    local d = 0
    if (x - y * 2) % 30 < 4 then d = d - 42 end              -- 锯齿撕裂带
    if x < 6 or x > 122 or y < 5 or y > 123 then d = d - 26 end -- 边缘毛边
    d = d - math.floor(n[y * 128 + x + 1] * 14)
    return clamp(192 + d, 0, 255), clamp(190 + d, 0, 255), clamp(184 + d, 0, 255)
  end)
end

local texShredded = function()
  local rnd = mkRng(18155)
  return buildTex(function(x, y)
    local s = ((x * 29 + y * 17) % 97) - 48                  -- 强碎屑噪声
    local v = clamp(125 + s, 0, 255)
    return v, clamp(v - 3, 0, 255), clamp(v - 6, 0, 255)
  end)
end

local texConfetti = function(r, g, b, mode)
  return buildTex(function(x, y)
    local dr, dg, db = 0, 0, 0
    if mode == "v" then                                      -- 纵向渐变
      dr, dg, db = 18 * y / H, 18 * y / H, 18 * y / H
    elseif mode == "shimmer" then                            -- 斜向闪光带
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

-- ── 10种纸片定义 ─────────────────────────────────────────────────────────
-- shape = {mode, aspect, scale, bend}
--   mode: 0矩形(方形=aspect1/细长条=aspect≪1) 1三角切角 2撕裂边 3揉皱屑
--         4不规则多边形(#1822径向谐波硬边, 每片不同) 5真三角形(#1822)
--   | aspect纵横比 | scale整体缩放 | bend弯曲
-- #1822(风主#8442): 废纸片x3+彩纸屑x4 形状两两各异, 覆盖5类形状:
--   不规则多边形(揉皱皱团/撕裂多角片) 细长条(碎屑毛边条/彩虹弯飘带)
--   三角形(红) 方形(金) 矩形(蓝); 出生每片大小随机(cs_emit 0.55~1.5×)
-- fallA = {flutterMul, tumbleMul, yawSpin, swayAmp}  翻滚/自旋/摆幅
-- fallB = {swayHz, glide, dragMul, massMul}          摆频/滑翔/阻力/质量
local PAPERS = {
  { -- 1. 报纸: 大张宽幅 — #8445 气动基线(展开态): 大面滑翔缓降+慢摆大幅;
    --    折叠态由脚本内气动状态机实时插值(见 paperAero 模块)
    id = "newspaper", cn = "报纸", en = "Newspaper",
    tr = { ja_JP = "新聞紙", fr_FR = "Journal", de_DE = "Zeitung", es_ES = "Diario" },
    shape = { 0, 1.3, 1.55, 0.22 },
    fallA = { 0.50, 1.35, 0.05, 380 }, fallB = { 0.32, 0.30, 1.15, 1.65 },
    tex = texNewspaper },
  { -- 2. 纸巾: 轻软大弯, 极轻乱舞
    id = "tissue", cn = "纸巾", en = "Tissue",
    tr = { ja_JP = "ティッシュ", fr_FR = "Mouchoir en papier", de_DE = "Taschentuch",
           es_ES = "Pañuelo de papel" },
    shape = { 0, 1.0, 1.15, 0.5 },
    fallA = { 2.0, 0.8, 0.05, 520 }, fallB = { 1.1, 0.0, 1.35, 0.3 },
    tex = texTissue },
  { -- 3. 信纸: 竖长平滑, 滑翔下降
    id = "letter", cn = "信纸", en = "Letter Paper",
    tr = { ja_JP = "レターペーパー", fr_FR = "Papier à lettre", de_DE = "Briefpapier",
           es_ES = "Papel de carta" },
    shape = { 0, 0.78, 1.0, 0.12 },
    fallA = { 0.5, 0.35, 0.03, 180 }, fallB = { 0.25, 0.8, 1.0, 0.85 },
    tex = texLetter },
  { -- 4. 废纸片·揉皱: 不规则多边形(皱缩团块轮廓), 快速翻滚
    id = "scrap_crumpled", cn = "废纸片·揉皱", en = "Crumpled Scrap",
    tr = { ja_JP = "くしゃくしゃの紙", fr_FR = "Morceau froissé", de_DE = "Zerknülltes Fragment",
           es_ES = "Trozo arrugado" },
    shape = { 3, 0.85, 0.80, 0.28 },
    fallA = { 1.2, 2.2, 0.1, 200 }, fallB = { 0.6, 0.0, 1.1, 0.9 },
    tex = texCrumpled },
  { -- 5. 废纸片·撕裂: 不规则多边形碎片(mode4硬边多角, 每片轮廓不同), 翻滚+自旋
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
  { -- 10. 彩纸屑·彩虹: 细长光滑弯飘带(aspect0.32+bend0.42, 与碎屑毛边条区分), 翻摆+滑翔
    id = "confetti_rainbow", cn = "彩纸屑·彩虹", en = "Confetti Rainbow",
    tr = { ja_JP = "虹色紙吹雪", fr_FR = "Confettis arc-en-ciel",
           de_DE = "Regenbogenkonfetti", es_ES = "Confeti arcoíris" },
    shape = { 0, 0.32, 0.55, 0.42 },
    fallA = { 1.5, 1.1, 1.2, 420 }, fallB = { 1.0, 0.5, 1.0, 0.65 },
    tex = texRainbow },
}

-- ── base64 编码(标准字母表, set_pixels用) ────────────────────────────────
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

-- ── #8445(风主) 报纸气动折叠 — 纯Lua实现(本体仅用通用API) ────────────────
-- 通道: set_params(shape.bend + fallA/fallB — VS/CS每帧读SSBO现存粒子即时生效)
-- 折叠形变=shape.bend连续通道(VS: mpos.z += bendV²·bend 纵向拱折):
--   · 平面尺寸(x/y投影)恒定不变 — 折叠绝不缩水(#8445风主钦定)
--   · VS每帧读取SSBO → 60fps连续平滑, 无关键帧跳变
-- 气动关联(真实信号驱动, 非随机表演):
--   · 面板风: viewer.currentSource → {dir}/.fcc_cache/{name}.fcc.json →
--     纸片发射器(selectedType=3)的windStrength — 用户拖风滑条, 报纸折叠态
--     实时响应(2s轮询+延迟写盘); 无风=展开慢飘, 满风=深折快坠
--   · 动压闭环: vTerm∝1/√drag(drag又由fold决定) → q → fold — 折叠降低
--     阻力→坠速↑→动压↑(折叠自持); 风停→展开→高阻→慢飘(因果可见)
-- ──────────────────────────────────────────────────────────────────────────
local THIS_PATH = debug.getinfo(1, "S").source:sub(2)   -- '@路径'→路径
local function fileSig(path)                            -- 内容hash(热重载监视)
  local f = io.open(path, "rb")
  if not f then return nil end
  local data = f:read("*a")
  f:close()
  local h = 5381
  for i = 1, #data do h = (h * 33 + data:byte(i)) % 4294967296 end
  return h
end

local function sstep(a, b, x)
  local t = (x - a) / (b - a)
  if t < 0 then return 0 elseif t > 1 then return 1 end
  return t * t * (3 - 2 * t)
end

-- 当前图片纸片发射器的面板风强度(0..1; 无配置/解析失败=0)
-- 优先级: fcc.env_get("viewer.currentSource") → {dir}/.fcc_cache/{name}.fcc.json
-- → particles[]中selectedType==3且active的windStrength取最大(主导发射器)
local function readPanelWind()
  local ok, src = pcall(function() return fcc.env_get("viewer.currentSource") end)
  if not ok or type(src) ~= "string" or #src == 0 then return 0 end
  local dir, name = src:match("^(.*)\\([^\\]+)$")
  if not dir then dir, name = src:match("^(.*)/([^/]+)$") end
  if not dir or not name then return 0 end
  local f = io.open(dir .. "/.fcc_cache/" .. name .. ".fcc.json", "rb")
  if not f then return 0 end
  local content = f:read("*a")
  f:close()
  local arr = content:match('"particles"%s*:%s*(%b[])')
  if not arr then return 0 end
  local best = 0
  for obj in arr:gmatch("%b{}") do
    local st = obj:match('"selectedType"%s*:%s*(%-?%d+)')
    if st and tonumber(st) == 3 then
      local act = obj:match('"active"%s*:%s*(%a+)')
      if act ~= "false" then
        local ws = obj:match('"windStrength"%s*:%s*([%d%.]+)')
        if ws then
          local v = tonumber(ws) or 0
          if v > best then best = v end
        end
      end
    end
  end
  return clamp(best / 22.0, 0, 1)   -- 面板风0..~22+ → 0..1
end

-- 报纸气动状态机(常驻on_update): 面板风+动压闭环 → foldF → bend/气动实时插值
local function startAero(gen)
  -- 气动两端点: 展开态(大面滑翔慢摆) / 折叠态(低阻快坠打转)
  local A0 = { 0.50, 1.35, 0.05, 380 }   -- fallA展开: flutter/tumble/yawSpin/swayAmp
  local A1 = { 0.32, 0.45, 0.35, 60 }    -- fallA折叠: 折纸低翻滚+快自旋
  local B0 = { 0.32, 0.30, 1.15, 1.65 }  -- fallB展开: swayHz/glide/drag/mass
  local B1 = { 0.95, 0.00, 0.28, 1.10 }  -- fallB折叠
  -- #8445风主二审("只是1/4弧度弯曲"): bend0.95折角仅44°/端 — 提到2.40
  -- (折角67°/端, V形开口45°=真对折形态; VS端bendAmt无钳制, 大值直通)
  local bend0, bend1 = 0.20, 2.40        -- shape.bend: 微拱→深折V形

  local foldF = 0          -- 折叠态 0..1
  local lastParamF = -1
  local panelWind = 0      -- 面板风(2s轮询)
  local nextPoll = 0
  local ph1 = math.random() * 6.28
  local ph2 = math.random() * 6.28
  -- #8445四轮(风主"折叠无过程"): 泊松阵风事件 — 每5-9s一次脉冲(幅度0.45-1.0,
  -- 1.8s线性衰减包络), 强度×panelWind(阵风是风的脉动, 无风时凭空起风不物理)
  local gustAmp, gustLeft = 0.0, 0.0
  local nextGust = 4 + math.random() * 5
  local tick, lastT = 0, nil

  fcc.on_update(function(t)
    if _G.__PAPERS_GEN ~= gen then return end   -- 旧代际回调自杀(热重载后)
    local dt = lastT and (t - lastT) or 0.1
    lastT = t
    if dt <= 0 or dt > 1 then dt = 0.1 end
    tick = tick + 1

    -- ① 面板风轮询(2s): 用户风滑条实时锚定(存档延迟写盘, 轮询吸收)
    if t >= nextPoll then
      nextPoll = t + 2.0
      local ok, w = pcall(readPanelWind)
      if ok and type(w) == "number" then panelWind = w end
    end
    -- 微尺度湍流起伏(10%微幅装饰 — 主循环靠阵风脉冲, 对比度拉满:
    -- 常态→平展滑翔, 阵风→深折快坠, 避免全程卡在半折叠中段)
    local turb = 0.5 + 0.5 * math.sin(t * 0.5 + ph1) * math.sin(t * 1.3 + ph2)

    -- 泊松阵风事件驱动(折→弛豫展→再折循环; 六轮加速): 2s脉冲=1.2s满幅
    -- 平台+0.8s线性释放; 间隔随风强缩短(强风=阵风密≈持续折叠/弱风=稀疏
    -- 轻折); 幅度×panelWind(阵风是风的脉动, 无风凭空起风不物理)
    if t >= nextGust then
      gustAmp = 0.75 + math.random() * 0.55
      gustLeft = 2.0
      nextGust = t + 1.2 + math.random() * 2.8 + (1 - panelWind) * 4
    end
    if gustLeft > 0 then gustLeft = gustLeft - dt end
    local gust = 0
    if gustLeft > 0 then
      local env = (gustLeft > 0.8) and 1.0 or (gustLeft / 0.8)
      gust = gustAmp * panelWind * env
    end

    -- ② 动压闭环: 当前drag定终端坠速(vTerm∝1/√drag), q=坠速+风压
    local dragCur = B0[3] + (B1[3] - B0[3]) * foldF
    local vTerm = 300 / math.sqrt(math.max(dragCur, 0.1))
    local windN = clamp(0.30 * panelWind + 0.10 * turb + gust, 0, 1)
    local q = clamp((0.55 * vTerm + 560 * windN) / 900, 0, 1)

    -- ③ 折叠惯性跟随(不对称: 折快1.2s / 展慢1.8s; τ再快则10Hz提交步进
    --    可感知跳变 — 深折幅度2.2×(dt/τ)≤0.19 bend/步, 翻滚姿态运动掩盖):
    --    阈值带(0.42,0.88)上移拉宽: 恒定风下q落动态带内, 阵风冲高深折/
    --    阵风歇弛豫展开(无风收敛展开/强风自持折叠/中风连续平衡)
    local tgt = sstep(0.42, 0.88, q)
    -- ③ 折叠惯性跟随(风主#8445六轮: "折叠展开是非常迅速的过程"!):
    --    折0.55s/展0.8s — 阵风瞬折(<0.6s满折)风歇速展; 10Hz提交步进≤0.4
    --    bend/步被翻滚姿态(tumbleMul1.35≈1.4转/s)运动掩盖, 视觉连续
    local tau = (tgt > foldF) and 0.55 or 0.8
    foldF = clamp(foldF + (tgt - foldF) * math.min(dt / tau, 1), 0, 1)

    -- ④ 连续提交(10Hz; fold动即提交):
    --    bend=折叠形变(平面尺寸不变) / fallA+fallB=气动特性随折叠实时改变
    if math.abs(foldF - lastParamF) > 0.002 then
      lastParamF = foldF
      local function mx(a, b) return a + (b - a) * foldF end
      fcc.rpc("particle", "set_params", {
        type = 3, variant = 0,
        shape = { 0, 1.3, 1.55, mx(bend0, bend1) },
        fallA = { mx(A0[1], A1[1]), mx(A0[2], A1[2]), mx(A0[3], A1[3]), mx(A0[4], A1[4]) },
        fallB = { mx(B0[1], B1[1]), mx(B0[2], B1[2]), mx(B0[3], B1[3]), mx(B0[4], B1[4]) } })
    end

    -- 诊断心跳(#1822六轮, 验证期): 2s落盘状态流 → D:\work\temp\papers_debug.log
    if tick % 20 == 0 then
      local df = io.open("D:/work/temp/papers_debug.log", "a")
      if df then
        df:write(("t=%.2f fold=%.3f bend=%.3f pw=%.3f gust=%.3f q=%.3f tgt=%.3f\n")
          :format(t, foldF, 0.2 + 2.2 * foldF, panelWind, gust, q, tgt))
        df:close()
      end
    end
  end)
end

-- ── 热重载watchdog(#8448六轮修): 独立于状态机的永生回调 ──────────────────
-- 根因(五轮事故): ①状态机回调内的fileSig检查在copy部分写入时dofile半文件,
--   头部已递增gen→旧代际全体自杀+dofile失败→全灭且永不恢复(重试逻辑死在
--   已死回调里) → set_params冻结、渲染恒定。
-- 修复: watchdog无gen检查(仅_G.__PAPERS_WD防重注册), 状态机死活不影响;
--   0.5Hz双稳确认(连续同hash才触发, 消copy中间态) + dofile失败下周期自愈。
if not _G.__PAPERS_WD then
  _G.__PAPERS_WD = true
  local wdSig = fileSig(THIS_PATH)
  fcc.on_update(function(t)
    if not _G.__PAPERS_WD then return end
    if math.floor(t * 2) % 2 ~= 0 then return end    -- 0.5Hz
    local sig = fileSig(THIS_PATH)
    if sig and wdSig and sig ~= wdSig then
      local sig2 = fileSig(THIS_PATH)                 -- 双稳确认
      if sig2 == sig then
        wdSig = sig
        print("[papers] watchdog: 检测到脚本修改, 热重载...")
        if not pcall(dofile, THIS_PATH) then
          print("[papers] watchdog: 热重载失败(下周期自愈重试)")
        end
      end
    end
  end)
end

-- ── 应用: 注册全部变体(幂等; 未就绪返回false供重试) ──────────────────────
local texCache = {}
local function applyOnce()
  local info = fcc.rpc("particle", "info")
  if not info or info.ready ~= true then return false end
  for i, d in ipairs(PAPERS) do
    local v = i - 1   -- 覆盖内置槽位 32+v (variant索引0..9)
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
  -- 不提交mesh: 保持C++原生paper quad(报纸折叠全走shape.bend连续通道,
  -- 平面尺寸恒定; #8445风主: 折叠绝不改变尺寸/无关键帧跳变)
  return true
end

math.randomseed((os.time() % 100000) + 1822)   -- 阵风相位/时刻每次运行不同
local gen = (_G.__PAPERS_GEN or 0) + 1         -- 代际号: 热重载后旧回调自杀
_G.__PAPERS_GEN = gen

local applied = applyOnce()
if applied then
  print("[papers] 10种纸片变体已注册(报纸气动折叠状态机已启动)")
  startAero(gen)
else
  -- 冷启动: 自动加载早于粒子GL就绪 → on_update轮询重试(就绪后一次到位)
  -- 失败上限保护: 贴图生成/上传持续失败时放弃并留日志(不无限刷)
  print("[papers] 粒子系统未就绪, 等待重试...")
  local attempts = 0
  fcc.on_update(function()
    if _G.__PAPERS_GEN ~= gen then return end
    if applied then return end
    attempts = attempts + 1
    if attempts > 200 then return end   -- ~数十秒后放弃
    local ok, err = pcall(applyOnce)
    if ok and err then
      applied = true
      print("[papers] 10种纸片变体已注册(延迟就绪, 气动状态机启动)")
      startAero(gen)
    elseif not ok and attempts == 200 then
      print("[papers] 注册重试达上限放弃: " .. tostring(err))
    end
  end)
end

return true
