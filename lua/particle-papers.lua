-- ============================================================================
-- particle-papers.lua — #1815(风主) 纸片粒子类别重构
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
-- 品类: 报纸 / 纸巾 / 信纸 / 废纸片×3(揉皱·撕裂·碎屑) / 彩纸屑×4(红·金·蓝·彩虹)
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
local texNewspaper = function()
  local rnd = mkRng(18150)
  local noise = {}
  for i = 1, 128 * 128 do noise[i] = rnd() end
  return buildTex(function(x, y)
    if y >= 3 and y <= 11 then                       -- 报头黑条
      local n = (x * 7 + y * 3) % 9
      return 44 + n, 44 + n, 50 + n
    end
    if x >= 8 and x <= 54 and y >= 20 and y <= 52 then -- 照片框
      if x <= 10 or x >= 52 or y <= 22 or y >= 50 then return 90, 90, 92 end
      local n = noise[y * 128 + x + 1] * 70
      return 120 + n, 118 + n, 116 + n
    end
    -- 双栏文字行
    local band = math.floor((y - 14) / 8)
    if y >= 14 and y <= 122 and band % 2 == 0 and
       ((x >= 8 and x <= 54) or (x >= 70 and x <= 120)) then
      if (x * 31 + band * 17) % 13 < 9 then
        local v = 62 + (x + band * 7) % 38
        return v, v, v + 3
      end
    end
    local n = noise[y * 128 + x + 1] * 7
    return 224 + n, 221 + n, 213 + n                 -- 泛黄纸底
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
  { -- 1. 报纸: 大张宽幅, 重摆慢振
    id = "newspaper", cn = "报纸", en = "Newspaper",
    tr = { ja_JP = "新聞紙", fr_FR = "Journal", de_DE = "Zeitung", es_ES = "Diario" },
    shape = { 0, 1.3, 1.55, 0.22 },
    fallA = { 0.55, 1.5, 0.08, 350 }, fallB = { 0.35, 0.0, 1.0, 1.6 },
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
  return true
end

local applied = applyOnce()
if applied then
  print("[papers] 10种纸片变体已注册(报纸/纸巾/信纸/废纸片x3/彩纸屑x4)")
else
  -- 冷启动: 自动加载早于粒子GL就绪 → on_update轮询重试(就绪后一次到位)
  -- 失败上限保护: 贴图生成/上传持续失败时放弃并留日志(不无限刷)
  print("[papers] 粒子系统未就绪, 等待重试...")
  local attempts = 0
  fcc.on_update(function()
    if applied then return end
    attempts = attempts + 1
    if attempts > 200 then return end   -- ~数十秒后放弃
    local ok, err = pcall(applyOnce)
    if ok and err then
      applied = true
      print("[papers] 10种纸片变体已注册(延迟就绪)")
    elseif not ok and attempts == 200 then
      print("[papers] 注册重试达上限放弃: " .. tostring(err))
    end
  end)
end

return true
