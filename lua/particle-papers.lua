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
--      #8442: 废纸片×3+彩纸屑×4 形状两两各异(皱缩团块/不规则多边形/细长条/
--      三角形/方形/矩形/三角切角五边), 出生每片大小随机(cs_emit 0.55~1.5×)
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
  { -- 2. 纸巾: 轻软大弯 — #8506气动复用彩纸屑·蓝(大幅左右摆动), 区别:
    -- 速度减半(dragMul 1.1→2.2 阻力加倍≈终端下落速度½)+翻滚减半(0.6→0.3)
    id = "tissue", cn = "纸巾", en = "Tissue",
    tr = { ja_JP = "ティッシュ", fr_FR = "Mouchoir en papier", de_DE = "Taschentuch",
           es_ES = "Pañuelo de papel" },
    shape = { 0, 1.0, 1.15, 0.5 },
    fallA = { 0.9, 0.3, 0.2, 600 }, fallB = { 0.8, 0.0, 2.2, 0.6 },
    tex = texTissue },
  { -- 3. 信纸: 竖长平滑 — #8506气动复用彩纸屑·蓝(大幅左右摆动, 同速同翻滚)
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
  { -- 10. 彩纸屑·彩虹: 三角切角(mode1切右上角=五边形感, #8442与碎屑37细长条解重复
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
// === #1822 lua注入: 报纸(fvidx==0) 气动V形折叠 — 纯GPU每帧, lua零每帧 ===
// 折角=uTime多频呼吸(泊松感)+per-particle相位差+发射器面板风增强
// (风主#8496禁止每帧lua: 状态机全部移入本GLSL, lua仅启动时提交一次)
if(type==3u && fvidx==0){
    float phN = fract(seed * 0.013) * 6.2832;
    // 阵风脉冲化(#8499风现实): 尖峰=快速折起, 谷底=完全展开驻留。
    // ★v13占比修复(风主#8505"全是折叠态毫无随机性"): v9/v10的pow6/5/6+
    //   门槛smoothstep(0.15,0.62)+基线0.18 → sin正半周50%时间foldAng>25°
    //   = 空中纸多数时间半折。v13: pow8/6/7压窄峰(sin>0.87才峰)+门槛抬高
    //   (0.35,0.80)+基线0.12 → 可感知折叠(>29°)占比~19%/频, 三频并集~30%
    //   — 空中2/3展开1/3折叠; 频率个体系数+相位差 → 谁在折完全随机
    // v12个体节奏: 频率×(0.78+0.5*rndF) 每片折-展周期各异(CS同款同步)
    float rndF = fract(sin(seed * 0.0617) * 43758.5453);
    float fqN = 0.78 + 0.50 * rndF;
    float p1N = pow(max(0.0, sin(uTime * 0.45 * fqN + phN)), 8.0);
    float p2N = pow(max(0.0, sin(uTime * 0.23 * fqN + phN * 2.1)), 6.0) * 0.85;
    float p3N = pow(max(0.0, sin(uTime * 0.71 * fqN + phN * 3.3)), 7.0) * 0.7;
    float pulseN = max(p1N, max(p2N, p3N));
    // 发射器面板风增强(VS直读emitters SSBO): 大风→折态驻留加深
    float wStrN = 0.0;
    int emIdN = int(particleData[base + 21]);
    if(emIdN >= 0 && emIdN < uEmitterWindCount)
        wStrN = clamp(length(emitters[emIdN].windEnv.xy) / 14.0, 0.0, 1.0);
    // ★v10解锁展开(风主#8501"只会折叠不会展开"根因): 旧driveN含动压加法项
    //   (+0.45*|pVel|/700) = 折态→快坠→动压恒≥0.3 → drive永不回落 → 永不展开
    //   的正反馈锁死! v10: driveN=pulse+基线+面板风(风驱动折起, 无坠速锁死);
    //   动压改乘法深度调制: 坠越快折痕越深(气动→折叠), 但pulse谷底foldAng≈0
    //   强制完全展开(重力项锁不死展开) — 真双向: 风折/坠深/风停展开
    float dynN = clamp(length(pVel) / 700.0, 0.0, 1.0);
    // v13: 基线0.18→0.12(谷底更彻底展开); 面板风0.5→0.55(风=折叠主因)
    float driveN = clamp(pulseN + 0.12 + 0.55 * wStrN, 0.0, 1.0);
    // v13门槛(0.15,0.62)→(0.35,0.80): 只有真脉冲峰才折(起折0.25s仍凌厉),
    // 峰平台drive>0.8=全折角; 深折1.62→1.50rad(86°, 细条不至于过分)
    float foldAng = min(mix(0.05, 1.50, smoothstep(0.35, 0.80, driveN))
                  * (0.90 + 0.20 * seedN)
                  * (0.80 + 0.45 * dynN), 1.75);
    if(foldAng > 0.002){
        // ★v9对折几何修复(风主#8492"重叠报纸不是V形折叠"根因):
        // 旧公式右翼z+=mx*fs/左翼z-=-mx*fs → 两翼一前一后=S形扭麻花,
        // 且与法线旋转(下sgn逻辑=右翼Ry(+φ)左翼Ry(-φ)=∧形对折)不一致!
        // 真对折=两翼绕竖直折痕相向合拢 → 位置z同向(两翼同侧向后窝,
        // ∧形折痕朝相机突出), 与法线旋转严格一致, 折痕光影几何统一;
        // x投影收窄+翼z深度=真3D折叠任意视角可辨
        float fs = sin(foldAng), fc = cos(foldAng);
        float mx = mpos.x;
        mpos.x = mx * fc;
        mpos.z -= abs(mx) * fs;
        float sgn = (mx >= 0.0) ? 1.0 : -1.0;
        mnor = normalize(vec3(mnor.x * fc + sgn * mnor.z * fs,
                              mnor.y,
                              mnor.z * fc - sgn * mnor.x * fs));
        mnorTrue = normalize(vec3(mnorTrue.x * fc + sgn * mnorTrue.z * fs,
                                  mnorTrue.y,
                                  mnorTrue.z * fc - sgn * mnorTrue.x * fs));
    }
    // v9: 删除旧 mnor.z+0.3 伪倾斜覆盖 — type3基础块(L495, 全变体)已有同款,
    // 此处重复叠加会压缩两翼法线差 → 折痕明暗对比减弱(#8498时代遗产);
    // 不锁姿态: 对折形变叠加自然翻滚, per-particle相位差群体永不整齐划一
}
// === #1822 lua注入: type3纸片 出生/消失淡入淡出0.6s(风主#8503) ===
// 同type16昆虫birthScale/deathScale语义(vs_particle_mesh L1505-1516):
// mesh整体均匀缩放(mpos×k ≡ size×k, mesh粒子worldPos=pos+rp*size) —
// 出生0.6s从0.3倍平滑长到全尺寸, 消亡最后0.6s缩回0.3倍, 告别瞬发闪现。
// 全type3变体生效(报纸/纸巾/信纸/废纸×3/彩屑×4); vLifeRatio/initLife
// 均在本钩子前声明(vs_particle_mesh L288/L148), 均匀缩放不改法线。
// ★必须if(type==3u)包裹: 注入点在main顶层(L911), 裸语句会波及全部粒子类型
if(type==3u){
    float ageSecF = (1.0 - vLifeRatio) * initLife;
    float remainSecF = vLifeRatio * initLife;
    float birthSF = smoothstep(0.0, 0.60, ageSecF);
    float deathSF = smoothstep(0.0, 0.60, remainSecF);
    mpos *= mix(0.3, 1.0, birthSF * deathSF);
}
]]

-- ★ 报纸折态 compute shader 气动(纯GPU): foldC(折叠状态真值)直接驱动 —
--   v10: 气动不再用坠速间接推断(spdN在速度未起时气动修正不生效),
--   改为与VS完全同源的foldC直接缩放气动参数 = 真"折叠/展开→气动变化":
--   折起→翻滚骤停+低阻疾坠+滑翔关闭; 展开→全量恢复自然乱舞缓降。
--   CS每帧本就执行注入代码 = 气动联动在GPU, lua零参与。
local PAPER_CS_AERO = [[
// === #1822 lua注入: 报纸(pv3==0) 折态气动+姿态收敛 — CS每帧GPU执行 ===
// ★v10双向闭环(风主#8501气动↔折叠):
//   ①气动→折叠(VS): 阵风脉冲+面板风→折起; 动压乘法加深折痕(不锁死展开)
//   ②折叠→气动(CS): foldC直接缩放 — 折态: 翻滚停/低阻疾坠/滑翔关;
//     展开: 气动全量恢复乱舞缓降。foldC=与VS同源重算(同pow6/5/6同smoothstep)
// ★折态姿态收敛(#8501"折叠后下落姿态毫无变化"): foldC驱动翻滚扭矩/角速度
//   强衰减+pitch朝个体对齐角收敛+roll回正 = 折叠前后姿态剧变(挺括定向
//   滑落), 展开恢复自然乱舞; 目标角带seed偏移±0.28rad → 挺括但不整齐
//   划一(非#8498全锁)。写回链: 钩子改pitch/roll/pitchVel局部量→L3366
//   积分块→L4390写p.rotation/p.angVel
if(pv3==0u){
    // ── foldC: 与VS折叠驱动v12完全同源(pulse三频max+基线+面板风; 无坠速项;
    //    rndF频率个体系数与VS同公式同seed → 折叠与姿态收敛严格同步) ──
    float phC = fract(seed * 0.013) * 6.2832;
    float fqC = 0.78 + 0.50 * fract(sin(seed * 0.0617) * 43758.5453);
    // v13同步VS: pow8/6/7窄峰+门槛(0.35,0.80)+基线0.12+风0.55 — foldC只在
    // 真脉冲峰激活(占比~30%), 姿态收敛/气动切换与折叠严格同相
    float q1C = pow(max(0.0, sin(time * 0.45 * fqC + phC)), 8.0);
    float q2C = pow(max(0.0, sin(time * 0.23 * fqC + phC * 2.1)), 6.0) * 0.85;
    float q3C = pow(max(0.0, sin(time * 0.71 * fqC + phC * 3.3)), 7.0) * 0.7;
    float wStrC = 0.0;
    int emIdC = int(p.extra.y);
    if(emIdC >= 0 && emIdC < uEmitterWindCount)
        wStrC = clamp(length(emitters[emIdC].windEnv.xy) / 14.0, 0.0, 1.0);
    float driveC = clamp(max(q1C, max(q2C, q3C)) + 0.12 + 0.55 * wStrC, 0.0, 1.0);
    float foldC = smoothstep(0.35, 0.80, driveC);
    // ── v12个体随机化(风主#8502"下落行为太统一缺少翻滚随机性"):
    // 每片永续的翻滚/自旋/阻力个体系数(seed派生, 与折态无关) —
    // 群体翻滚幅度/快慢/沉浮节奏各异, 同变体也无两只相同
    float rndT = fract(sin(seed * 0.0521) * 43758.5453);
    float rndD = fract(sin(seed * 0.0291) * 16384.0 + 0.5);
    paperFA.y *= 0.55 + 1.00 * rndT;        // 翻滚扭矩个体0.55~1.55
    paperFA.z *= 0.50 + 1.20 * rndD;        // yaw自旋个体0.50~1.70
    paperFB.z *= 0.85 + 0.30 * rndT;        // 阻力个体0.85~1.15(沉浮快慢差异)
    // ── ②折叠→气动: foldC直接驱动(折态果→气动变, 展开即恢复; v12折态保留翻滚余量) ──
    paperFA.y *= mix(1.0, 0.35, foldC);     // 折态→翻滚骤减但保留35%(半折纸风中仍晃翻)
    paperFA.x *= mix(1.0, 0.55, foldC);     // flutterMul: 折态→颤振减弱
    paperFB.z *= mix(1.0, 0.50, foldC);     // dragMul: 折态→阻力降→疾坠
    paperFB.y *= mix(1.0, 0.0, foldC);      // glide: 折态滑翔关闭(纯落体), 展开缓降
    // ── v12风力/湍流响应修复(风主#8502"湍流参数毫无效果"):
    // 根因①: cs_physics L3316纸片扭矩块无turbFactor项 → 湍流滑条对纸片
    //   翻滚零接入(叶子L3294/L3312有pitchNoise*turbFactor, 纸片分支漏配);
    // 根因②: windFactor=0.32落叶级 → 面板风力推纸片弱。
    // 注入修复: 风感×2.2(0.32→0.70大而轻纸片, 滑条仍线性) + 湍流感×1.8
    //   (drift漂移L656同步) + 补齐湍流翻滚扭矩(perlin噪声×turbFactor,
    //   个体系数0.4~1.6×seed→群体翻滚各不相同; 折态×(1-0.7foldC)气动稳)
    windFactor *= 2.2;
    turbFactor *= 1.8;
    float turbPk = max(turbFactor, 0.6) * 20.0;
    float turbGate = 1.0 - 0.7 * foldC;
    pitchVel += perlin3D(vec3(seed * 0.1, time * 0.8, pos.y * 0.008))
              * turbPk * (0.4 + 1.2 * rndT) * dt * turbGate;
    yawVel   += perlin3D(vec3(seed * 0.05, time * 0.5, seed * 0.3))
              * turbPk * 0.45 * dt * turbGate;
    // ── 折态姿态收敛(v12调柔保留翻滚余量): 目标角=对齐角+大范围个体偏移
    // (pitch±46°/roll±26°)+折痕气动钟摆微摆 — 折叠前后姿态剧变且折态彼此
    // 不同, 收敛率放慢(pitch 1.2/roll 1.6)留自然残摆
    if(foldC > 0.003){
        paperFA.z *= mix(1.0, 0.45, foldC);   // yawSpin: 折态自旋减半保留
        pitchVel *= mix(1.0, 0.88, foldC);
        float tpC = floor(pitch / 3.14159 + 0.5) * 3.14159
                  + (seedA - 0.5) * 1.6
                  + sin(time * 1.3 + seedC * 6.2832) * 0.10;
        pitch += (tpC - pitch) * min(0.5, 1.2 * foldC * dt);
        float trC = (seedB - 0.5) * 0.9
                  + sin(time * 1.1 + seedA * 6.2832) * 0.08;
        roll += (trC - roll) * min(0.5, 1.6 * foldC * dt);
    }
}
]]

-- ★ 彩纸屑随机色 FS 注入(纯lua, 风主#8505"未指定自定义颜色时每片出生随机"):
--   fs_particle_mesh 通用分支 @LUA_INJECT:fs_paper_color 标记行(本体仅标记)。
--   hue=-1哨兵(未指定色)→vAtlasColor=1直通贴图色路径; 红38/金39/蓝40按
--   vSeed每片固定随机色相旋转(出生即定, 一生不变, HSL转HSV域); 彩虹41
--   保持渐变语义; vAtlasColor=0(用户指定色)不进本分支(自定义色优先)
local PAPER_FS_COLOR = [[
// === #1822 lua注入: 彩纸屑每片随机色相+金属光泽(未指定自定义颜色时) ===
// 随机色相: 红槽38/金39/蓝40; 彩虹41保持渐变; 报纸等其他变体不旋转
if(vType==3u && vTexIdx>=38 && vTexIdx<=40){
    float hpR = fract(vSeed * 0.0457) * 360.0;
    vec3 hsvC = rgb2hsv(col);
    hsvC.x = fract(hsvC.x + hpR / 360.0);
    col = hsv2rgb(hsvC);
}
// ★金属光泽(风主#8506): 全彩纸屑变体38-41 — 铝箔/金属彩带质感。
// 方向高光(per-emitter光方向fsLightDir+视图空间法线) + 广域反光 +
// 掠射角闪光(翻滚时不同朝向闪烁=金属片特征)
if(vType==3u && vTexIdx>=38 && vTexIdx<=41){
    vec3 Lm = fsLightDir();
    vec3 Nm = normalize(vNormalVS);
    if(Nm.z < 0.0) Nm = -Nm;                          // 纸片双面
    vec3 Hm = normalize(Lm + vec3(0.0, 0.0, 1.0));    // V=(0,0,1)视图空间
    float specM  = pow(max(dot(Nm, Hm), 0.0), 28.0);  // 尖锐镜面高光
    float sheenM = pow(max(dot(Nm, Lm), 0.0), 3.0);   // 广域金属反光
    float glintM = pow(1.0 - abs(Nm.z), 6.0);         // 掠射角边缘闪光
    col += vec3(1.0, 0.98, 0.92) * specM * 0.9;
    col += col * sheenM * 0.45;
    col += vec3(1.0, 0.99, 0.95) * glintM * 0.35;
}
]]

-- 提交全部 shader 注入(幂等: 内容相同注入代数不变不重编)
local function submitShaders()
  local r1 = fcc.rpc("shader", "set_inject",
                     { hook = "vs_type_deform", code = NEWSPAPER_VS_DEFORM })
  local r2 = fcc.rpc("shader", "set_inject",
                     { hook = "cs_paper_aero", code = PAPER_CS_AERO })
  local r3 = fcc.rpc("shader", "set_inject",
                     { hook = "fs_paper_color", code = PAPER_FS_COLOR })
  local ok1 = type(r1) == "table" and r1.ok == true
  local ok2 = type(r2) == "table" and r2.ok == true
  local ok3 = type(r3) == "table" and r3.ok == true
  print("[papers] shader注入: vs_type_deform=" .. tostring(ok1) ..
        " cs_paper_aero=" .. tostring(ok2) ..
        " fs_paper_color=" .. tostring(ok3) ..
        " (gen=" .. tostring(r1 and r1.gen or "?") .. "/" ..
        tostring(r2 and r2.gen or "?") .. "/" ..
        tostring(r3 and r3.gen or "?") .. ")")
  return ok1 and ok2 and ok3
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


-- ── 热重载watchdog(#8448/#8476): 文件热更新必需 — 唯一常驻回调, 0.5Hz
-- 双稳确认仅读文件hash(#8496禁止的是每帧做实际工作的lua — 折叠/气动已
-- 全部GPU化, watchdog仅服务热更新能力)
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
