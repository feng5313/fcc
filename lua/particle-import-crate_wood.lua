-- ============================================================================
-- particle-import-crate_wood.lua — 导入3D模型粒子类型 (特效面板"导入"自动生成)
-- 模型: D:/work/worktrees/birds/temp/crate_wood.glb
-- 本脚本是该类型的唯一注册源: 启动自动加载; 编辑保存后自动热重载
-- (改 density/fitLength 等参数即刻生效并重建模型)。
-- ============================================================================
local NAME = [[木箱]]
local PATH = [[D:/work/worktrees/birds/temp/crate_wood.glb]]
local TEXDIR = [[D:/work/worktrees/birds/temp]]
local CFG = {
  density = 0.650,      -- 水中密度g/cm³(0=禁用; <1上浮 =1悬浮 >1下沉)
  size = 70.0,         -- 默认粒子大小
  life = 30.0,         -- 寿命秒(30顶格=无限常驻)
  fitLength = 0.432,    -- 体型归一长度
  maxTris = 0,        -- 每变体三角面预算(0=不限制)
  yawQuarters = 0,     -- 朝向(0-3 ×90°)
  items = {
    { model = 0, name = [[crate_wood]] },
  },
}
local TAG = [[import:crate_wood]]

local function applyOnce()
  local r = fcc.rpc("particle", "register_type", {
    name = NAME, behavior = 18,   -- 18=静态mesh域(通用3D模型渲染)
    variants = #CFG.items, density = CFG.density, size = CFG.size,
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
      id = "crate_wood_" .. i, cn = it.name, en = it.name })
  end
  local items = {}
  for i, it in ipairs(CFG.items) do
    items[#items + 1] = { model = it.model, variant = i - 1 } end
  local m = fcc.rpc("particle", "model_to_particle", {
    path = PATH, type = ty, items = items,
    fitLength = CFG.fitLength, max_tris = CFG.maxTris,
    yawQuarters = CFG.yawQuarters, tex_dirs = { TEXDIR } })
  if type(m) ~= "table" or not m.ok then
    print("[" .. TAG .. "] model_to_particle: " .. tostring(m and m.error))
    return false end
  _G[TAG .. ".TYPE"] = ty
  print("[" .. TAG .. "] 注册完成 type=" .. ty .. " 变体" .. #items)
  return true
end

-- 幂等重试(register_type同名幂等; 粒子/GL未就绪自动重试)
local KEY = "__IMP_crate_wood"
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
