-- ============================================================================
-- particle-papers.lua — #1822/#8442 纸片类别 + #8445 报纸气动折叠
--
-- ★ 契约(风主#8473/#8474/#8475/#8476/#8478):
--   纸片新行为(含V形折叠)完全用本脚本实现 — 形变逻辑以 GLSL 字符串
--   形式写在本文件里, 经 shader.set_inject 通用API运行时注入
--   vs_particle_mesh/cs_physics 的 @LUA_INJECT 钩子并热编译;
--   折叠每帧在 vertex shader(GPU)执行, lua 零每帧几何计算;
--   本体零纸片逻辑(只提供通用注入API)。
--
-- 内容:
--   1. 10种纸片变体(槽位32..41): register_variant+i18n 六语言 /
--      set_params(shape mode0-5: 矩形/方形/三角切角/撕裂/揉皱/多边形…) /
--      set_pixels 程序化128×128贴图
--      #8442: 废纸片×3+彩纸屑×4 形状两两各异(矩形/方形/三角形/不规则
--      多边形/细长条), 出生每片大小随机(cs_emit 0.55~1.5×)
--   2. NEWSPAPER_VS_DEFORM: 报纸V形折叠 vertex shader 代码(lua持有,
--      注入 vs_type_deform 钩子) — 两翼绕脊线(muv.y=0.5)旋转+法线同步,
--      折角=user.x(SSBO每帧读; 气动状态机10Hz写)+seed每片±15%差异;
--      折态pitch锁定(V形侧对镜头两翼张开); xy投影收窄任意视角可辨
--   3. PAPER_CS_AERO: 报纸折态 compute shader 气动(lua持有, 注入
--      cs_paper_aero 钩子) — per-particle 折角×速度 → 翻滚阻尼/阻力
--      修正(快纸片折得更稳, 与VS形变同源闭环)
--   4. 气动状态机(on_update 10Hz节流): 面板风+动压闭环 → foldF 惯性
--      (τ折0.9s/展1.3s) → set_params 连续插值(fallA/fallB 气动特性+
--      user.x 折角) — 折叠改变气动/气动改变折叠双向耦合
--   5. 热重载: watchdog 1Hz监视本文件 hash → dofile 自重载(代际号
--      _G.__PAPERS_GEN 防旧回调); 重载后幂等重提交注入(内容相同不重编)。
--      shader文件热重载(#1632)与lua注入正交共存。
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
-- #8445(风主): 报纸文字细密化 — 行周期10px, 字符点阵13px槽, 双级亮度
-- 笔画, 双栏+中缝+页脚, 视觉密度≈旧版2.2倍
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

-- ── 10种纸片定义(#8442 形状两两各异) ─────────────────────────────────────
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
  { -- 10. 彩纸屑·彩虹: 细长光滑弯飘带(aspect0.32+bend0.42)
    id = "confetti_rainbow", cn = "彩纸屑·彩虹", en = "Confetti Rainbow",
    tr = { ja_JP = "虹色紙吹雪", fr_FR = "Confettis arc-en-ciel",
           de_DE = "Regenbogenkonfetti", es_ES = "Confeti arcoíris" },
    shape = { 0, 0.32, 0.55, 0.42 },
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
-- ★ #8445 报纸 V形折叠 — vertex shader 代码(本脚本持有, 注入运行)
-- ============================================================================
-- 经 fcc.rpc("shader","set_inject",{hook="vs_type_deform"}) 注入
-- vs_particle_mesh 的 @LUA_INJECT:vs_type_deform 标记行, 每帧GPU执行。
-- 作用域(vs_particle_mesh 钩子处可见变量):
--   type(uint) mpos mnor mnorTrue muv / fvidx(变体号) seed seedN /
--   pitch roll(可改, 下方通用旋转消费) / varParams SSBO / pVel
-- 折角驱动 = varParams[3*64+0*4+3].x (user通道; 气动状态机10Hz写SSBO,
-- GPU每帧读 → 折叠连续平滑, lua零每帧几何计算)。
-- 几何: 两翼绕脊线(muv.y=0.5)旋转 — y投影收窄(cos)+翼z深度(sin) = 真3D
-- 折叠任意视角可辨(旧bendV²纯z平移透视差1.2%不可见的根治)。
local NEWSPAPER_VS_DEFORM = [[
// === #1822 lua注入: 报纸(fvidx==0) 气动V形折叠 — 每帧GPU执行 ===
if(type==3u && fvidx==0){
    vec4 npUser = varParams[3*64 + 0*4 + 3];      // user通道(x=折角rad)
    // 每片折角差异±10%(seedN): 同一阵风下各纸片折起程度天然不同
    float foldAng = clamp(npUser.x * (0.90 + 0.20 * seedN), 0.0, 1.62);
    if(foldAng > 0.002){
        float fs = sin(foldAng), fc = cos(foldAng);
        float my = mpos.y;
        mpos.y = my * fc;
        mpos.z += (my >= 0.0) ? (my * fs) : (-my * fs);
        // 翼法线同步旋转(折痕光照硬边=真实纸片折痕); 真实法线随动(FS背面剔除)
        float sgn = (my >= 0.0) ? 1.0 : -1.0;
        mnor = normalize(vec3(mnor.x,
                              mnor.y * fc + sgn * mnor.z * fs,
                              mnor.z * fc - sgn * mnor.y * fs));
        mnorTrue = normalize(vec3(mnorTrue.x,
                                  mnorTrue.y * fc + sgn * mnorTrue.z * fs,
                                  mnorTrue.z * fc - sgn * mnorTrue.y * fs));
    }
    mnor = normalize(vec3(mnor.xy, mnor.z + 0.3));
    // 折态姿态锁定: V形折纸空气动力稳定姿态=脊线侧对镜头(两翼在屏幕
    // 上下张开成V字, 任意roll下V形轮廓锁定可见); 提前到43°起锁
    float foldLock = smoothstep(0.5, 1.05, foldAng);
    pitch = mix(pitch, 1.5708, foldLock);
}
]]

-- ★ #8445 报纸折态 compute shader 气动(本脚本持有, 注入运行)
-- 经 cs_paper_aero 钩子注入 cs_physics 纸片参数块(type==3u块内,
-- pv3/paperFA/paperFB/paperUser/massInv/p 可见), CS每帧GPU执行。
-- per-particle 气动闭环: 折角(与VS同源user.x)×本片速度 → 翻滚阻尼/
-- 颤振修正 — 快速下坠的折纸更稳(纸飞机效应), 与CPU气动状态机的全局
-- fallA插值叠加但不重复(状态机管宏观过程, 此处管per-particle差异)。
local PAPER_CS_AERO = [[
// === #1822 lua注入: 报纸(pv3==0) 折态气动 — CS每帧GPU执行 ===
if(pv3==0u){
    float foldG = clamp(paperUser.x / 1.5, 0.0, 1.0);
    if(foldG > 0.01){
        // 本片速度归一(终端坠速域~900px/s): 快折纸=稳定滑翔(纸飞机),
        // 慢折纸=保持颤摆(半折纸片气动不稳定, 真实观感)
        float spdN = clamp(length(p.velLife.xyz) / 900.0, 0.0, 1.0);
        float stab = foldG * (0.45 + 0.55 * spdN);
        paperFA.y *= mix(1.0, 0.35, stab);      // tumbleMul↓: 折+快→翻滚骤减
        paperFA.x *= mix(1.0, 0.70, stab);      // flutterMul↓: 折态颤振减弱
    }
}
]]

-- 提交全部 shader 注入(幂等: 内容相同注入代数不变不重编)
local function submitShaders()
  local r1 = fcc.rpc("shader", "set_inject",
                     { hook = "vs_type_deform", code = NEWSPAPER_VS_DEFORM })
  local r2 = fcc.rpc("shader", "set_inject",
                     { hook = "cs_paper_aero", code = PAPER_CS_AERO })
  local ok1 = type(r1) == "table" and r1.ok == true
  local ok2 = type(r2) == "table" and r2.ok == true
  print("[papers] shader注入: vs_type_deform=" .. tostring(ok1) ..
        " cs_paper_aero=" .. tostring(ok2) ..
        " (gen=" .. tostring(r1 and r1.gen or "?") .. "/" ..
        tostring(r2 and r2.gen or "?") .. ")")
  return ok1 and ok2
end

-- ── #8445 报纸气动状态机(低频参数驱动; 折叠形变在VS) ─────────────────────
-- THIS_PATH: source 惯用取文件路径 — 兼容宿主 chunkname 无"@"前缀的
-- 情形(旧版 lua_plugin loadbuffer 无@ → sub(2)砍首字符 → fileSig 永败)
local srcInfo = debug.getinfo(1, "S").source
local THIS_PATH = (srcInfo:sub(1, 1) == "@") and srcInfo:sub(2) or srcInfo
local function fileSig(path)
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

-- 面板风(0..1): viewer.currentSource → .fcc_cache/{name}.fcc.json →
-- 纸片发射器(selectedType==3, active)的 windStrength 最大值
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
  return clamp(best / 22.0, 0, 1)
end

-- 气动状态机: 面板风+动压闭环 → foldF惯性 → 10Hz set_params
--   user.x = foldF*1.5 rad 折角(VS注入代码消费, GPU每帧读)
--   fallA/fallB = 气动特性随折叠实时插值(展开滑翔↔折叠快坠)
local function startAero(gen)
  local A0 = { 0.50, 1.35, 0.05, 380 }   -- fallA展开
  local A1 = { 0.32, 0.12, 0.35, 60 }    -- fallA折叠(翻滚近停, V形稳定)
  local B0 = { 0.32, 0.30, 1.15, 1.65 }  -- fallB展开
  local B1 = { 0.95, 0.00, 0.28, 1.10 }  -- fallB折叠
  -- 折角映射(user.x): 下限26°基线微折 + 满折83° — foldF仅0.3即43°明显
  -- 可见(翼投影收窄27%), 过程全程可辨; 满折79°时V开口22°两翼几乎对合
  local FOLD_MIN, FOLD_MAX = 0.46, 1.45

  local foldF = 0
  local lastParamF = -1
  local panelWind = 0
  local nextPoll = 0
  local ph1 = math.random() * 6.28
  local ph2 = math.random() * 6.28
  -- 泊松阵风: 3.6s脉冲=2.1s满幅平台(深折驻留, 人眼确认V形)+1.5s释放;
  -- 间隔2.5-6s随风强缩短
  local gustAmp, gustLeft = 0.0, 0.0
  local nextGust = 4 + math.random() * 5
  local lastT = nil

  fcc.on_update(function(t)
    if _G.__PAPERS_GEN ~= gen then return end   -- 旧代际回调自杀
    local dt = lastT and (t - lastT) or 0.1
    lastT = t
    if dt <= 0 or dt > 1 then dt = 0.1 end

    -- ① 面板风轮询(2s)
    if t >= nextPoll then
      nextPoll = t + 2.0
      local ok, w = pcall(readPanelWind)
      if ok and type(w) == "number" then panelWind = w end
    end
    local turb = 0.5 + 0.5 * math.sin(t * 0.5 + ph1) * math.sin(t * 1.3 + ph2)

    -- 阵风事件(幅度×max(panelWind,0.55)保底: 无面板风读数时仍有强折叠
    -- 循环 — 风主钦定"折叠/展开过程要肉眼可辨"; 面板有风时叠加增强)
    if t >= nextGust then
      gustAmp = 0.75 + math.random() * 0.55
      gustLeft = 3.6
      nextGust = t + 2.5 + math.random() * 3.5 + (1 - panelWind) * 3
    end
    if gustLeft > 0 then gustLeft = gustLeft - dt end
    local gust = 0
    if gustLeft > 0 then
      local env = (gustLeft > 1.5) and 1.0 or (gustLeft / 1.5)
      gust = gustAmp * math.max(panelWind, 0.55) * env
    end

    -- ② 动压闭环: drag定终端坠速(vTerm∝1/√drag), q=坠速+风压
    local pwEff = panelWind
    if _G.__PAPERS_WIND_OVERRIDE ~= nil then pwEff = _G.__PAPERS_WIND_OVERRIDE end
    local dragCur = B0[3] + (B1[3] - B0[3]) * foldF
    local vTerm = 300 / math.sqrt(math.max(dragCur, 0.1))
    local windN = clamp(0.30 * pwEff + 0.10 * turb + gust, 0, 1)
    local q = clamp((0.25 * vTerm + 560 * windN) / 700, 0, 1)

    -- ③ 折叠惯性(折0.7s快折/展1.3s缓展 — 风主"折叠是非常迅速的过程")
    -- sstep窗口(0.35,0.75): 阵风q 0.47-0.72 → foldF 0.2-0.93 全程明显
    -- (旧窗0.42-0.88太靠上, 阵风q够不到深折区=折叠不可见的根因)
    local tgt = sstep(0.35, 0.75, q)
    local tau = (tgt > foldF) and 0.7 or 1.3
    foldF = clamp(foldF + (tgt - foldF) * math.min(dt / tau, 1), 0, 1)

    -- ④ 10Hz节流提交(fold动才提交): user.x折角 + 气动插值
    --    (参数走SSBO, VS/CS注入代码GPU每帧消费 — lua零每帧几何计算)
    if math.abs(foldF - lastParamF) > 0.002 then
      lastParamF = foldF
      local function mx(a, b) return a + (b - a) * foldF end
      fcc.rpc("particle", "set_params", {
        type = 3, variant = 0,
        shape = { 0, 1.3, 1.55, 0.001 },    -- bend微(随机弯0.1幅度), 折角走user
        user = { FOLD_MIN + (FOLD_MAX - FOLD_MIN) * foldF, 0, 0, 0 },
        fallA = { mx(A0[1], A1[1]), mx(A0[2], A1[2]), mx(A0[3], A1[3]), mx(A0[4], A1[4]) },
        fallB = { mx(B0[1], B1[1]), mx(B0[2], B1[2]), mx(B0[3], B1[3]), mx(B0[4], B1[4]) } })
    end
  end)
end

-- ── 热重载watchdog(#8448): 永生回调, 0.5Hz双稳确认, dofile自重载 ─────────
-- 重载后本脚本重执行: 重新注册变体+重提交注入(幂等)+重启状态机(代际号)
if not _G.__PAPERS_WD then
  _G.__PAPERS_WD = true
  local wdSig = fileSig(THIS_PATH)
  fcc.on_update(function(t)
    if not _G.__PAPERS_WD then return end
    if math.floor(t * 2) % 2 ~= 0 then return end    -- 0.5Hz
    local sig = fileSig(THIS_PATH)
    if sig and wdSig and sig ~= wdSig then
      local sig2 = fileSig(THIS_PATH)                 -- 双稳确认(消copy中间态)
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
  print("[papers] v6 WATCHDOG触发成功: 10种纸片+V折shader注入(气动状态机启动)")
  startAero(gen)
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
      print("[papers] 10种纸片变体已注册(延迟就绪, 气动状态机启动)")
      startAero(gen)
    elseif not ok and attempts == 200 then
      print("[papers] 注册重试达上限放弃: " .. tostring(err))
    end
  end)
end

return true
