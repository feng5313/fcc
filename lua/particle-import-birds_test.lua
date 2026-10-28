-- ============================================================================
-- particle-import-birds_test.lua — 导入3D模型粒子类型 (特效面板"导入"自动生成)
-- 模型: D:/downloads/t/birds.glb
-- 本脚本是该类型的唯一注册源: 启动自动加载; 编辑保存后自动热重载
-- (改 density/fitLength 等参数即刻生效并重建模型)。预设列表按钮按名
-- (NAME)绑定本类型 — hidden=true 不进类型按钮区。
-- ============================================================================
local NAME = [[birds_test]]
local PATH = [[D:/downloads/t/birds.glb]]
local TEXDIR = [[D:\downloads\t]]
local CFG = {
  density = 1.000,      -- 水中密度g/cm³(0=禁用; <1上浮 =1悬浮 >1下沉)
  size = 40.0,          -- 默认粒子大小
  life = 30.0,          -- 寿命秒(30顶格=无限常驻)
  fitLength = 0.432,    -- 鱼群内嵌统一缩放基准(#11494, 导入自动)
  maxTris = 0,          -- 面数上限(0=全量不限制)
  skeletal = true,      -- 骨骼动画(true=默认clip自动播; false=静态)
  yawQuarters = 0,      -- 朝向(0-3 ×90°)
  items = {
    { model = 0, name = [[Bird]] },
    { model = 1, name = [[Bird]] },
    { model = 3, name = [[Bird_02]] },
  },
}
local TAG = [[import:birds_test]]

local function applyOnce()
  local r = fcc.rpc("particle", "register_type", {
    name = NAME, behavior = 18,   -- 18=静态mesh域(通用3D模型渲染)
    variants = #CFG.items, density = CFG.density, size = CFG.size,
    hidden = true,     -- 预设列表入口(#11494); 不进类型按钮区
    panel = { { param = "vfxA", label = [[密度(g/cm³)]], min = 0.05, max = 20.0,
      fmt = "%.2f g/cm³", default = CFG.density,
      tip = [[水中密度(浮力交互): <1上浮 =1悬浮 >1下沉; 拖动即时生效]] } },
    defaults = {
      life = CFG.life,   -- 寿命(30顶格=无限常驻; 否则n秒消亡)
      speed = 0,         -- 初速0(重力/受风保持自然默认: 掉落+漂移)
    },
    count = 30, light_roll = 90, light_pitch = 15, _caller = TAG })
  if type(r) ~= "table" or not r.ok then
    print("[" .. TAG .. "] register_type: " .. tostring(r and r.error))
    return false end
  local ty = r.type
  for i, it in ipairs(CFG.items) do
    fcc.rpc("particle", "register_variant", {
      type = ty,   -- slot缺省=段内自动顺序分配(动态类型绝对槽位免猜)
      id = "birds_test_" .. i, cn = it.name, en = it.name })
  end
  local items = {}
  for i, it in ipairs(CFG.items) do
    items[#items + 1] = { model = it.model, variant = i - 1 } end
  local m = fcc.rpc("particle", "model_to_particle", {
    path = PATH, type = ty, items = items,
    fitLength = CFG.fitLength, max_tris = CFG.maxTris,
    skeletal = CFG.skeletal,
    yawQuarters = CFG.yawQuarters, tex_dirs = { TEXDIR } })
  if type(m) ~= "table" or not m.ok then
    print("[" .. TAG .. "] model_to_particle: " .. tostring(m and m.error))
    return false end
  _G[TAG .. ".TYPE"] = ty
  print("[" .. TAG .. "] 注册完成 type=" .. ty .. " 变体" .. #items)
  return true
end

-- 幂等重试(register_type同名幂等; 粒子/GL未就绪自动重试)
local KEY = "__IMP_birds_test"
local gen = (_G[KEY] or 0) + 1
_G[KEY] = gen
local applied = false
local function tryApply()
  local ok, r = pcall(applyOnce)
  applied = ok and r == true
end
tryApply()
if not applied then
  local n = 0
  fcc.on_update(function()
    if _G[KEY] ~= gen or applied then return end
    n = n + 1
    if n > 600 then return end
    tryApply()
    if applied then print("[" .. TAG .. "] 延迟就绪: 注册完成")
    elseif n == 600 then print("[" .. TAG .. "] 重试达上限放弃") end
  end)
end
