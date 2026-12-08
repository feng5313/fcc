-- fcc-api: >=2
-- ============================================================================
-- weather.lua — 实时天气预报扩展 
--
-- 功能:
--   获取当地实时天气(open-meteo, 免费无密钥), 用天气系统呈现实时模拟:
--   降水类型/强度(雨/雪/冰雹)、云量/密度、云风速/风向、雾、闪电、
--   昼夜时刻(当地真实时间) 全部与真实天气联动。
--
-- UI (weather_panel.cpp 天气粒子区块下方「实时天气」):
--   开关 / 地址·城市输入框(空=本脚本 IP 自动检测并填入) / 更新周期滑条
--   (默认30分钟) — 经 Env weather.live.* 双向互通; 状态行发布到
--   weather.live.status (定位/天气概况/更新时刻/错误)。
--
-- 数据链:
--   定位: ip-api.com (主) / ipwho.is (备) → 城市+经纬度
--   地名: geocoding-api.open-meteo.com (用户输入 → 经纬度)
--   天气: api.open-meteo.com current (WMO code + 云量/风/降水/当地时刻)
--
-- 生命周期:
--   开启边沿 → 快照用户天气参数; 关闭边沿 → 恢复快照(手动设置回归)。
--   图片切换 → 立即重应用最近天气(无需等下个周期)。
--   网络失败 → 60秒退避重试。全程 fcc.async 协程异步, UI 零阻塞。
-- ============================================================================

local fcc = fcc

-- 宿主能力检查: 需要 Env 桥(v30+) + 事件定时器 + 异步HTTP
if not fcc or not fcc.env_get or not fcc.env_set
   or not fcc.events or not fcc.events.timer then
    return
end
if not fcc.async or not fcc.http_get_async then
    fcc.log("[实时天气] 宿主缺少异步HTTP, 扩展未加载")
    return
end

-- ---------------------------------------------------------------------------
-- i18n: 词条注册 (中文为 key/fallback)
-- ---------------------------------------------------------------------------
local function regI18n()
    local langs = {
        en_US = {
            ["定位中…"] = "Locating…",
            ["获取天气中…"] = "Fetching weather…",
            ["未找到地点"] = "Location not found",
            ["定位失败，请手动输入城市"] = "Locating failed, enter a city manually",
            ["网络错误，稍后重试"] = "Network error, retrying later",
            ["已恢复手动设置"] = "Manual settings restored",
            ["更新于 %s"] = "updated at %s",
            ["晴"] = "Clear", ["基本晴"] = "Mostly clear", ["多云"] = "Partly cloudy",
            ["阴"] = "Overcast", ["雾"] = "Fog", ["冻雾"] = "Freezing fog",
            ["毛毛雨"] = "Light drizzle", ["中毛毛雨"] = "Drizzle",
            ["浓毛毛雨"] = "Dense drizzle", ["冻毛毛雨"] = "Freezing drizzle",
            ["浓冻毛毛雨"] = "Dense freezing drizzle",
            ["小雨"] = "Light rain", ["中雨"] = "Rain", ["大雨"] = "Heavy rain",
            ["冻雨"] = "Freezing rain", ["强冻雨"] = "Heavy freezing rain",
            ["小雪"] = "Light snow", ["中雪"] = "Snow", ["大雪"] = "Heavy snow",
            ["雪粒"] = "Snow grains",
            ["小阵雨"] = "Light showers", ["阵雨"] = "Showers",
            ["强阵雨"] = "Violent showers",
            ["小阵雪"] = "Light snow showers", ["大阵雪"] = "Heavy snow showers",
            ["雷暴"] = "Thunderstorm", ["雷暴伴冰雹"] = "Thunderstorm, hail",
            ["强雷暴伴冰雹"] = "Severe thunderstorm, hail",
        },
        ja_JP = {
            ["定位中…"] = "現在地特定中…",
            ["获取天气中…"] = "天気取得中…",
            ["未找到地点"] = "場所が見つかりません",
            ["定位失败，请手动输入城市"] = "特定失敗、都市を手入力してください",
            ["网络错误，稍后重试"] = "通信エラー、後で再試行",
            ["已恢复手动设置"] = "手動設定に戻しました",
            ["更新于 %s"] = "%s 更新",
            ["晴"] = "晴", ["基本晴"] = "概ね晴", ["多云"] = "一時曇",
            ["阴"] = "曇", ["雾"] = "霧", ["冻雾"] = "着氷性の霧",
            ["毛毛雨"] = "霧雨", ["中毛毛雨"] = "霧雨",
            ["浓毛毛雨"] = "濃い霧雨", ["冻毛毛雨"] = "着氷性の霧雨",
            ["浓冻毛毛雨"] = "濃い着氷性の霧雨",
            ["小雨"] = "小雨", ["中雨"] = "雨", ["大雨"] = "大雨",
            ["冻雨"] = "着氷性の雨", ["强冻雨"] = "激しい着氷性の雨",
            ["小雪"] = "小雪", ["中雪"] = "雪", ["大雪"] = "大雪",
            ["雪粒"] = "霧雪",
            ["小阵雨"] = "弱いにわか雨", ["阵雨"] = "にわか雨",
            ["强阵雨"] = "激しいにわか雨",
            ["小阵雪"] = "弱いにわか雪", ["大阵雪"] = "強いにわか雪",
            ["雷暴"] = "雷雨", ["雷暴伴冰雹"] = "雷雨・雹",
            ["强雷暴伴冰雹"] = "激しい雷雨・雹",
        },
        fr_FR = {
            ["定位中…"] = "Localisation…",
            ["获取天气中…"] = "Récupération…",
            ["未找到地点"] = "Lieu introuvable",
            ["定位失败，请手动输入城市"] = "Échec, saisissez une ville",
            ["网络错误，稍后重试"] = "Erreur réseau, nouvelle tentative",
            ["已恢复手动设置"] = "Réglages manuels restaurés",
            ["更新于 %s"] = "mis à jour à %s",
            ["晴"] = "Clair", ["基本晴"] = "Peu nuageux", ["多云"] = "Partiellement nuageux",
            ["阴"] = "Couvert", ["雾"] = "Brouillard", ["冻雾"] = "Brouillard givrant",
            ["毛毛雨"] = "Bruine légère", ["中毛毛雨"] = "Bruine",
            ["浓毛毛雨"] = "Bruine forte", ["冻毛毛雨"] = "Bruine givrante",
            ["浓冻毛毛雨"] = "Bruine givrante forte",
            ["小雨"] = "Pluie faible", ["中雨"] = "Pluie", ["大雨"] = "Pluie forte",
            ["冻雨"] = "Pluie givrante", ["强冻雨"] = "Pluie givrante forte",
            ["小雪"] = "Neige faible", ["中雪"] = "Neige", ["大雪"] = "Neige forte",
            ["雪粒"] = "Grains de neige",
            ["小阵雨"] = "Averses faibles", ["阵雨"] = "Averses",
            ["强阵雨"] = "Averses violentes",
            ["小阵雪"] = "Averses de neige faibles", ["大阵雪"] = "Averses de neige fortes",
            ["雷暴"] = "Orage", ["雷暴伴冰雹"] = "Orage et grêle",
            ["强雷暴伴冰雹"] = "Orage violent et grêle",
        },
        de_DE = {
            ["定位中…"] = "Standort wird ermittelt…",
            ["获取天气中…"] = "Wetter wird geladen…",
            ["未找到地点"] = "Ort nicht gefunden",
            ["定位失败，请手动输入城市"] = "Fehlgeschlagen, Stadt eingeben",
            ["网络错误，稍后重试"] = "Netzwerkfehler, Wiederholung",
            ["已恢复手动设置"] = "Manuelle Einstellungen wiederhergestellt",
            ["更新于 %s"] = "aktualisiert um %s",
            ["晴"] = "Klar", ["基本晴"] = "Überwiegend klar", ["多云"] = "Teilweise bewölkt",
            ["阴"] = "Bedeckt", ["雾"] = "Nebel", ["冻雾"] = "Reifnebel",
            ["毛毛雨"] = "Leichter Nieselregen", ["中毛毛雨"] = "Nieselregen",
            ["浓毛毛雨"] = "Dichter Nieselregen", ["冻毛毛雨"] = "Gefrierender Nieselregen",
            ["浓冻毛毛雨"] = "Dichter gefrierender Nieselregen",
            ["小雨"] = "Leichter Regen", ["中雨"] = "Regen", ["大雨"] = "Starker Regen",
            ["冻雨"] = "Gefrierender Regen", ["强冻雨"] = "Starker gefrierender Regen",
            ["小雪"] = "Leichter Schnee", ["中雪"] = "Schnee", ["大雪"] = "Starker Schnee",
            ["雪粒"] = "Schneegriesel",
            ["小阵雨"] = "Leichte Schauer", ["阵雨"] = "Schauer",
            ["强阵雨"] = "Heftige Schauer",
            ["小阵雪"] = "Leichte Schneeschauer", ["大阵雪"] = "Starke Schneeschauer",
            ["雷暴"] = "Gewitter", ["雷暴伴冰雹"] = "Gewitter mit Hagel",
            ["强雷暴伴冰雹"] = "Schweres Gewitter mit Hagel",
        },
        es_ES = {
            ["定位中…"] = "Localizando…",
            ["获取天气中…"] = "Obteniendo clima…",
            ["未找到地点"] = "Lugar no encontrado",
            ["定位失败，请手动输入城市"] = "Falló, introduzca una ciudad",
            ["网络错误，稍后重试"] = "Error de red, reintentando",
            ["已恢复手动设置"] = "Ajustes manuales restaurados",
            ["更新于 %s"] = "actualizado a las %s",
            ["晴"] = "Despejado", ["基本晴"] = "Poco nublado", ["多云"] = "Parcialmente nublado",
            ["阴"] = "Cubierto", ["雾"] = "Niebla", ["冻雾"] = "Niebla helada",
            ["毛毛雨"] = "Llovizna ligera", ["中毛毛雨"] = "Llovizna",
            ["浓毛毛雨"] = "Llovizna intensa", ["冻毛毛雨"] = "Llovizna helada",
            ["浓冻毛毛雨"] = "Llovizna helada intensa",
            ["小雨"] = "Lluvia ligera", ["中雨"] = "Lluvia", ["大雨"] = "Lluvia intensa",
            ["冻雨"] = "Lluvia helada", ["强冻雨"] = "Lluvia helada intensa",
            ["小雪"] = "Nieve ligera", ["中雪"] = "Nieve", ["大雪"] = "Nieve intensa",
            ["雪粒"] = "Granos de nieve",
            ["小阵雨"] = "Chubascos ligeros", ["阵雨"] = "Chubascos",
            ["强阵雨"] = "Chubascos violentos",
            ["小阵雪"] = "Chubascos de nieve ligeros", ["大阵雪"] = "Chubascos de nieve intensos",
            ["雷暴"] = "Tormenta", ["雷暴伴冰雹"] = "Tormenta con granizo",
            ["强雷暴伴冰雹"] = "Tormenta severa con granizo",
        },
    }
    if fcc.add_translation then
        for lang, entries in pairs(langs) do
            for key, val in pairs(entries) do
                fcc.add_translation(lang, key, val)
            end
        end
    end
end
regI18n()

local function tr(key) return fcc.tr(key) end

-- ---------------------------------------------------------------------------
-- 工具
-- ---------------------------------------------------------------------------
local function clamp(v, lo, hi)
    if v < lo then return lo end
    if v > hi then return hi end
    return v
end

local function envget(n) return fcc.env_get(n) end
local function envset(n, v) return fcc.env_set(n, v) end
local function nowSec() return os.time() end

local function setStatus(txt)
    if txt and txt ~= "" then envset("weather.live.status", txt) end
end

local function currentImage()
    if fcc.viewer_get_current_source then
        return fcc.viewer_get_current_source() or ""
    end
    return ""
end

-- ---------------------------------------------------------------------------
-- 运行状态
-- ---------------------------------------------------------------------------
local S = {
    geo = nil,          -- {lat=, lon=, name=} 当前坐标缓存
    geoLoc = nil,       -- geo 对应的地址串 (变更→重新编码)
    locSeen = nil,      -- tick 上次见到的地址串 (变更→立即刷新)
    lastWX = nil,       -- 最近应用的天气参数 (切图重应用)
    lastImage = nil,
    nextUpdate = 0,     -- 下次刷新时刻 (os.time; 失败60秒/成功周期)
    busy = false,       -- 刷新周期进行中
    wasEnabled = false, -- 开关边沿检测
    saved = nil,        -- 开启时的用户参数快照
}

-- GET + JSON 解码 (协程内, 出错返回 nil)
local function httpJson(url)
    local body = fcc.http_get_async(url)
    if not body or body == "" then return nil end
    local ok, d = pcall(fcc.json_decode, body)
    if not ok or type(d) ~= "table" then return nil end
    return d
end

-- 地名编码语言跟随界面语言 (open-meteo geocoding language 参数)
local function geoLang()
    if fcc.get_language then
        local l = fcc.get_language() or ""
        if l == "zh_CN" then return "zh" end
        return "en"
    end
    return "zh"
end

-- ---------------------------------------------------------------------------
-- 定位 (IP 自动检测 → 城市+经纬度)
-- ---------------------------------------------------------------------------
local function detectByIP()
    -- 主: ip-api.com (HTTP, 免费); 备: ipwho.is (HTTPS)
    -- 城市名语言跟随界面(zh 填中文名, 便于直接显示)
    local ipLang = geoLang() == "zh" and "zh-CN" or "en"
    local d = httpJson("http://ip-api.com/json/?fields=status,city,lat,lon&lang=" .. ipLang)
    if d and d.status == "success" and d.lat and d.lon then
        return { lat = d.lat, lon = d.lon, name = d.city or "" }
    end
    d = httpJson("https://ipwho.is/")
    if d and d.success == true and d.latitude and d.longitude then
        return { lat = d.latitude, lon = d.longitude, name = d.city or "" }
    end
    return nil
end

-- 地名 → 经纬度 (open-meteo geocoding)
-- 索引按语言分库(中文地名在 en 库常无结果, 反之亦然) → 双语回退
local function geocodeQuery(q, lang)
    local url = "https://geocoding-api.open-meteo.com/v1/search?name=" ..
                fcc.url_encode(q) .. "&count=1&language=" .. lang .. "&format=json"
    local d = httpJson(url)
    local r = d and d.results and d.results[1]
    if r and r.latitude and r.longitude then
        return { lat = r.latitude, lon = r.longitude, name = r.name or q }
    end
    return nil
end

local function geocode(q)
    local first = geoLang()
    local second = first == "zh" and "en" or "zh"
    local r = geocodeQuery(q, first) or geocodeQuery(q, second)
    if not r then
        setStatus(tr("未找到地点") .. ": " .. q)
        return nil
    end
    return r
end

-- ---------------------------------------------------------------------------
-- 天气获取与映射 (open-meteo current, WMO code)
-- ---------------------------------------------------------------------------
local function fetchWeather(geo)
    local url = string.format(
        "https://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f" ..
        "&current=temperature_2m,weather_code,cloud_cover,wind_speed_10m," ..
        "wind_direction_10m,precipitation,snowfall,is_day" ..
        "&wind_speed_unit=ms&timezone=auto",
        geo.lat, geo.lon)
    local d = httpJson(url)
    local cur = d and d.current
    if type(cur) ~= "table" then return nil end
    return cur
end

-- WMO weather code → 中文描述 (i18n key)
local WMO_ZH = {
    [0] = "晴", [1] = "基本晴", [2] = "多云", [3] = "阴",
    [45] = "雾", [48] = "冻雾",
    [51] = "毛毛雨", [53] = "中毛毛雨", [55] = "浓毛毛雨",
    [56] = "冻毛毛雨", [57] = "浓冻毛毛雨",
    [61] = "小雨", [63] = "中雨", [65] = "大雨",
    [66] = "冻雨", [67] = "强冻雨",
    [71] = "小雪", [73] = "中雪", [75] = "大雪", [77] = "雪粒",
    [80] = "小阵雨", [81] = "阵雨", [82] = "强阵雨",
    [85] = "小阵雪", [86] = "大阵雪",
    [95] = "雷暴", [96] = "雷暴伴冰雹", [99] = "强雷暴伴冰雹",
}

-- 降水类型/强度查表 (WMO code → {kind, intensity})
local PRECIP = {
    [51] = {1, 0.15}, [53] = {1, 0.25}, [55] = {1, 0.35},
    [56] = {1, 0.20}, [57] = {1, 0.30},
    [61] = {1, 0.30}, [63] = {1, 0.55}, [65] = {1, 0.90},
    [66] = {1, 0.40}, [67] = {1, 0.70},
    [71] = {3, 0.25}, [73] = {3, 0.55}, [75] = {3, 0.85},
    [77] = {3, 0.35}, [85] = {3, 0.45}, [86] = {3, 0.75},
    [80] = {1, 0.35}, [81] = {1, 0.60}, [82] = {1, 0.95},
    [95] = {1, 0.75},
    [96] = {4, 0.60}, [99] = {4, 0.90},
}

-- current → 天气系统参数 (weather.* env 键值)
local function mapCurrent(c)
    local code = c.weather_code or 0
    local cc = tonumber(c.cloud_cover) or -1
    local precipMm = tonumber(c.precipitation) or 0
    local snowCm = tonumber(c.snowfall) or 0

    -- 降水类型与强度
    local kind, inten = 0, 0.0
    local pe = PRECIP[code]
    if pe then
        kind, inten = pe[1], pe[2]
    elseif snowCm > 0 then
        kind, inten = 3, clamp(0.2 + snowCm * 0.15, 0.25, 0.9)
    elseif precipMm > 0.1 then
        kind, inten = 1, clamp(precipMm / 8, 0.15, 0.9)
    end
    -- 实测降水量修正 (毫米对齐强度)
    if kind == 1 and precipMm > 0 then
        inten = clamp(math.max(inten, precipMm / 8), 0.10, 1.0)
    end

    -- 云量: 实测%优先; 无值按 code 档 (#15896: 面积比语义 — ratio=真实云层/
    -- 天空面积比, env 写 weather.cloudCoverageRatio 经标定映射进 cloudCoverage)
    local ratio
    if cc >= 0 then
        ratio = cc / 100.0
    else
        ratio = ({[0] = 0.06, 0.16, 0.42, 0.85})[math.min(code, 3)] or 0.5
    end

    -- 雾 / 浑浊度
    local fog = 0.15
    local turb = 2.0
    if code == 45 then fog, turb = 0.55, 5.0
    elseif code == 48 then fog, turb = 0.70, 5.0
    elseif ratio > 0.85 then turb = 2.6 end

    -- 风: m/s (气象"来向"+180°=吹去向, weather.cloudWindDir 为吹去向)
    local wind = clamp(tonumber(c.wind_speed_10m) or 3, 0, 40)
    local wdir = ((tonumber(c.wind_direction_10m) or 0) + 180) % 360

    -- 闪电 (雷暴)
    local lightn = 0.0
    if code == 95 then lightn = 0.8
    elseif code == 96 or code == 99 then lightn = 0.9 end

    -- 昼夜时刻: current.time 当地 ISO8601 "2026-10-10T14:30"
    local tod = 14.0
    if type(c.time) == "string" then
        local h, m = c.time:match("T(%d+):(%d+)")
        if h then tod = tonumber(h) + tonumber(m) / 60.0 end
    end

    return {
        precipKind = kind,
        precipIntensity = inten,
        cloudCoverageRatio = ratio,
        cloudWind = wind,
        cloudWindDir = wdir,
        fogDensity = fog,
        turbidity = turb,
        lightning = lightn,
        timeOfDay = tod,
        autoCycle = false,   -- 实时天气接管昼夜时钟
    }
end

-- ---------------------------------------------------------------------------
-- 应用 / 快照 / 恢复
-- ---------------------------------------------------------------------------
local APPLY_KEYS = {
    "precipKind", "precipIntensity", "lightning", "cloudCoverageRatio",
    "cloudDensity", "cloudWind", "cloudWindDir", "fogDensity", "turbidity",
    "timeOfDay", "autoCycle",
}

local function applyWX(wx)
    -- 接管标志: 实时值为运行期覆盖, 不落盘 per-image(磁盘保持用户手设);
    -- 关闭恢复快照后由 tick 复位 false
    envset("weather.live.apply", true)
    for k, v in pairs(wx) do envset("weather." .. k, v) end
    -- (#15896) 云密度跟随生效覆盖率 (cov→dens=0.35+cov×0.35 原标定关系,
    -- cov=映射后生效值 — env 写 ratio 后回读)
    local cov = envget("weather.cloudCoverage")
    envset("weather.cloudDensity", 0.35 + cov * 0.35)
end

local function snapshotParams()
    local t = {}
    for _, k in ipairs(APPLY_KEYS) do t[k] = envget("weather." .. k) end
    return t
end

local function restoreParams(t)
    if not t then return end
    for _, k in ipairs(APPLY_KEYS) do
        local v = t[k]
        if v ~= nil then envset("weather." .. k, v) end
    end
end

-- ---------------------------------------------------------------------------
-- 刷新周期 (协程内): 定位/地理编码 → 获取天气 → 应用 + 状态行
-- 返回 true=成功, false+已设状态=失败
-- ---------------------------------------------------------------------------
local function refreshCycle()
    local loc = ""
    if type(envget("weather.live.location")) == "string" then
        loc = envget("weather.live.location"):gsub("^%s+", ""):gsub("%s+$", "")
    end

    local geo
    if loc == "" then
        -- 地址空: IP 自动检测并填入输入框
        setStatus(tr("定位中…"))
        geo = detectByIP()
        if not geo then
            setStatus(tr("网络错误，稍后重试"))
            return false
        end
        if geo.name == "" then
            -- 定位成功但无城市名: 不回填, 提示手动输入
            setStatus(tr("定位失败，请手动输入城市"))
            return false
        end
        envset("weather.live.location", geo.name)   -- 自动填入
        S.geoLoc = geo.name
        S.locSeen = geo.name   -- 回填即本周期地址, 免二次触发
    elseif S.geo and S.geoLoc == loc then
        geo = S.geo   -- 地址未变, 沿用缓存坐标
    else
        geo = geocode(loc)
        if not geo then
            setStatus(tr("未找到地点") .. ": " .. loc)
            return false
        end
        S.geoLoc = loc
    end
    S.geo = geo

    setStatus(tr("获取天气中…"))
    local cur = fetchWeather(geo)
    if not cur then
        setStatus(tr("网络错误，稍后重试"))
        return false
    end

    local wx = mapCurrent(cur)
    S.lastWX = wx
    S.lastImage = currentImage()
    applyWX(wx)

    -- 状态行: "上海 19°C 晴 · 更新于 14:30"
    local parts = {}
    local name = geo.name or ""
    local temp = tonumber(cur.temperature_2m)
    if name ~= "" then parts[#parts + 1] = name end
    if temp then parts[#parts + 1] = string.format("%.0f°C", temp) end
    parts[#parts + 1] = tr(WMO_ZH[cur.weather_code or 0] or "—")
    local s = table.concat(parts, " ")
    local hhmm = (type(cur.time) == "string" and cur.time:match("T(%d%d:%d%d)")) or ""
    if hhmm ~= "" then s = s .. " · " .. string.format(tr("更新于 %s"), hhmm) end
    setStatus(s)
    return true
end

-- ---------------------------------------------------------------------------
-- 主循环 (1秒节拍; 地址变更~1.2秒稳定性去抖后立即刷新)
-- ---------------------------------------------------------------------------
local function tickInner()
    local enabled = envget("weather.live.enabled")
    if not enabled then
        if S.wasEnabled then
            S.wasEnabled = false
            S.geo, S.geoLoc, S.locSeen = nil, nil, nil
            S.lastWX, S.lastImage = nil, nil
            S.nextUpdate = 0
            restoreParams(S.saved)
            S.saved = nil
            envset("weather.live.apply", false)   -- 恢复完成, 解除落盘抑制
            setStatus(tr("已恢复手动设置"))
        end
        return
    end

    if not S.wasEnabled then
        S.wasEnabled = true
        S.saved = snapshotParams()
        S.nextUpdate = 0    -- 立即刷新
    end

    if S.busy then return end

    -- 图片切换: per-image 参数被新图覆盖 → 立即重应用最近天气
    local img = currentImage()
    if S.lastWX and S.lastImage and img ~= S.lastImage then
        S.lastImage = img
        applyWX(S.lastWX)
    end

    local t = nowSec()
    local loc = envget("weather.live.location") or ""
    -- 地址变更(用户输入/自动检测回填) → 立即刷新。
    -- 稳定性去抖: 输入框每次编辑即提交, 连续按键持续推后触发时刻,
    -- 停止输入~1.2s后刷新(避免中文逐字提交触发部分地名地理编码)
    if S.locSeen == nil or loc ~= S.locSeen then
        S.locSeen = loc
        S.nextUpdate = t + 1.2
    end
    if t < S.nextUpdate then return end

    -- 异步刷新 (HTTP 期间 Lua state 空闲, 渲染零阻塞)
    S.busy = true
    fcc.async(function()
        local ok, res = pcall(refreshCycle)
        local period = tonumber(envget("weather.live.periodMin")) or 30
        if period < 1 then period = 1 end
        if ok and res == true then
            S.nextUpdate = nowSec() + period * 60   -- 成功: 按更新周期
        else
            if not ok then
                fcc.log("[实时天气] 刷新失败: " .. tostring(res))
                setStatus(tr("网络错误，稍后重试"))
            end
            S.nextUpdate = nowSec() + 60            -- 失败: 60秒重试
        end
        S.busy = false
    end)
end

local function tick()
    local ok, err = pcall(tickInner)
    if not ok then fcc.log("[实时天气] tick错误: " .. tostring(err)) end
end

fcc.events.timer(1.0, tick)

fcc.log("[实时天气] weather.lua 已加载 (open-meteo 实时天气模拟)")
