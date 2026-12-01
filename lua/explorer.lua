-- ===========================================================================
-- explorer.lua v11 — Picasa-style Bottom Filmstrip for fcc
--
-- Key design:
--   • Background: soft top fade → 50% opaque (shadow-like), see-through to image
--   • No thumbnail borders (clean Picasa look)
--   • Progressive edge scroll: 0.2x~10x reference speed, mouse position drives speed
--   • i18n: Lua-managed translations via fcc.add_translation + fcc.tr (5 languages)
--   • Click navigation deferred to post-End (fixes frame stutter)
--   • Frame-rate-independent smooth scroll (exponential decay, dt-aware)
--   • Center-on-current: snapNext prevents open-jump; smoothApproach handles rest
--   • Short-list centering via animated M_contentOffset (no jump on transitions)
--   • Delete: recycle bin + remove from list + auto-advance + toast notification
--   • Touch-style drag scroll: hold LMB on strip and slide — finger-follow while
--     held (with rubber-band overscroll resistance), inertial fling on release
--     (sampled velocity, exponential decay, hard stop at bounds), like mobile apps
--   • Video cover = .fcc_cache/<stem>.jpg (host thumbnail disk cache file,
--     统一 JPEG — host thumbCacheFind 只认 .jpg);
--     "Set as Cover" overwrites it in place (jpeg fallback + stale-file cleanup)
-- ===========================================================================

local M = {}

-- ── ImGui style var indices ─────────────────────────────────────────────────
local SVAR_WindowPadding     = 2
local SVAR_WindowRounding    = 3
local SVAR_WindowBorderSize  = 4
local SVAR_ItemSpacing       = 14

-- ── ImGuiCol indices ────────────────────────────────────────────────────────
local COL_WindowBg = 2
local COL_PopupBg  = 4
local COL_Border   = 5

-- ── Window flag bits (custom decodeWinFlags mapping, NOT standard ImGui) ─────
-- 1=NoResize  2=NoCollapse  4=NoMove  16=NoScrollbar  64=NoTitleBar
local WIN_FLAGS = 1 + 2 + 4 + 16 + 64  -- = 87

-- ── Palette (bar body alpha=0.5; top fades to 0 for a soft shadow edge) ─────
local C = {
    barBg    = {0.071, 0.071, 0.082, 0.5},
    tDim     = {0.430, 0.430, 0.470, 1.0},
}

-- Soft vertical gradient: transparent at top → barBg alpha below (window-local).
-- Uses GPU MultiColor fill — stacked translucent rects cause stripe banding.
local function drawBarBackground(w, h)
    if w <= 0 or h <= 0 then return end
    local r, g, b = C.barBg[1], C.barBg[2], C.barBg[3]
    local aMax = C.barBg[4]
    local fadeH = math.min(h * 0.45, math.max(32, h * 0.28))
    if fadeH > h then fadeH = h end
    if fcc.ui_draw_rect_gradient_v then
        fcc.ui_draw_rect_gradient_v(0, 0, w, fadeH, r, g, b, 0.0, aMax)
        if fadeH < h then
            fcc.ui_draw_rect_filled(0, fadeH, w, h - fadeH, r, g, b, aMax)
        end
    elseif fcc.ui_draw_rect_filled then
        fcc.ui_draw_rect_filled(0, 0, w, h, r, g, b, aMax)
    end
end

-- ── Layout ──────────────────────────────────────────────────────────────────
-- Display sizes (zoom). Always decode at max display size so GPU never upscales.
-- Layout: fixed height (THUMB), width follows aspect ratio (no square letterboxing).
local ThumbSizes = {48, 64, 80, 96, 112, 128, 160, 192, 224, 256}
local thumbIdx   = 4
local thumbFineSz = 0   -- Shift精细缩放: >0=连续像素尺寸(覆盖预设档); 预设缩放时清零
local THUMB_REQ  = ThumbSizes[#ThumbSizes]  -- 256
local THUMB_MIN  = 16
local THUMB_GAP  = 4
local BAR_PAD    = 8
local MAX_ASPECT = 2.5  -- cap ultra-wide so panoramas don't dominate the strip
local function THUMB()  return thumbFineSz > 0 and thumbFineSz or ThumbSizes[thumbIdx] end
local function BAR_H()  return math.floor(THUMB() * 1.35) + BAR_PAD * 2 end

-- Aspect for layout/draw; unknown → square until thumb arrives.
local function thumbAspect(path)
    local t = path and M.thumbs and M.thumbs[path]
    if t and t.w > 0 and t.h > 0 then return t.w / t.h end
    if t and t.origW > 0 and t.origH > 0 then return t.origW / t.origH end
    return 1.0
end

-- Draw size: fit to fixed height, width = height * aspect (clamped).
local function thumbDrawSize(path, thumbSz, scale)
    scale = scale or 1.0
    local aspect = thumbAspect(path)
    if aspect > MAX_ASPECT then aspect = MAX_ASPECT end
    if aspect < 1.0 / MAX_ASPECT then aspect = 1.0 / MAX_ASPECT end
    local ih = thumbSz * scale
    local iw = ih * aspect
    return iw, ih
end

-- ── 多页虚拟条目折叠视图 (#2923 PDF逐页预览条) ──
-- 宿主列表已把多页插件格式文件展开为 "#pN" 逐页条目。显示策略:
-- 当前多页文件显示全部页, 非当前多页文件折叠为首页(#p0)单条目。
-- 显示索引 di(0-based) 经 dispMap 映射到宿主 viewer 索引;
-- 布局/可见范围/跟焦/渲染循环全部工作在显示域。
local dispMap = nil      -- { [di+1] = viewerIdx }
local dispKey = ""
local dispCurIdx = -1    -- 当前项在显示域的位置
local pageTotals = {}    -- base物理路径 → 页数(#2945 缩略图底部「页/总页」文字)

local function parsePageKey(p)
    -- 返回 base(物理路径), page(-1=普通条目, >=0=页条目)
    local h = p and p:find("#p", 1, true)
    if not h then return p, -1 end
    return p:sub(1, h - 1), (tonumber(p:sub(h + 2)) or 0)
end

local function ensureDisplayMap(curIdx, fileCount)
    local key = tostring(curIdx) .. "|" .. tostring(fileCount)
    if dispKey == key then return dispMap, #dispMap, dispCurIdx end
    dispKey = key
    local m = {}
    pageTotals = {}
    local curBase = nil
    if curIdx >= 0 and curIdx < fileCount then
        curBase = parsePageKey(fcc.get_file_path(curIdx) or "")
    end
    for i = 0, fileCount - 1 do
        local p = fcc.get_file_path(i) or ""
        local base, page = parsePageKey(p)
        if page >= 0 then pageTotals[base] = (pageTotals[base] or 0) + 1 end
        -- 普通条目/页0/当前多页文件的任意页 → 显示;
        -- 非当前多页文件的后续页(page>0)折叠
        if page <= 0 or base == curBase then m[#m + 1] = i end
    end
    dispMap = m
    dispCurIdx = -1
    for di = 1, #m do
        if m[di] == curIdx then dispCurIdx = di - 1; break end
    end
    return dispMap, #dispMap, dispCurIdx
end

-- 显示索引(0-based) → 条目 path(宿主 source 串, 含 #pN 页键)
local function dispPath(di)
    local vi = dispMap and dispMap[di + 1]
    if not vi then return nil end
    return fcc.get_file_path(vi)
end

-- Prefix layout: layoutX[i]=cell left, layoutW[i]=cell width, totalW=sum.
-- Cache by (fileCount, thumbSz, aspectFingerprint) — avoid O(N) every frame.
local layoutCache = { n = -1, sz = -1, fp = "", x = nil, w = nil, total = 0 }
local function layoutFingerprint(fileCount)
    -- Sample ready thumbs' aspects; changes when new thumbs arrive near viewport
    local bits = {}
    local step = math.max(1, math.floor(fileCount / 64))
    for i = 0, fileCount - 1, step do
        local path = dispPath(i)
        local a = thumbAspect(path)
        bits[#bits + 1] = string.format("%.2f", a)
    end
    return table.concat(bits, ",")
end

local function buildLayout(fileCount, thumbSz)
    local fp = layoutFingerprint(fileCount)
    if layoutCache.n == fileCount and layoutCache.sz == thumbSz
       and layoutCache.fp == fp and layoutCache.x then
        return layoutCache.x, layoutCache.w, layoutCache.total, fp
    end
    local layoutX, layoutW = {}, {}
    local pos = 0
    for i = 0, fileCount - 1 do
        local path = dispPath(i)
        local iw = select(1, thumbDrawSize(path, thumbSz, 1.0))
        local cw = iw + THUMB_GAP
        layoutX[i] = pos
        layoutW[i] = cw
        pos = pos + cw
    end
    layoutCache.n = fileCount
    layoutCache.sz = thumbSz
    layoutCache.fp = fp
    layoutCache.x = layoutX
    layoutCache.w = layoutW
    layoutCache.total = pos
    return layoutX, layoutW, pos, fp
end

local function findVisibleRange(layoutX, layoutW, fileCount, scrollOffset, viewW, margin)
    if fileCount <= 0 then return 0, -1 end
    margin = margin or 0
    local left = scrollOffset - margin
    local right = scrollOffset + viewW + margin
    -- first i with cell right > left
    local lo, hi = 0, fileCount - 1
    while lo < hi do
        local mid = math.floor((lo + hi) / 2)
        if layoutX[mid] + layoutW[mid] <= left then lo = mid + 1 else hi = mid end
    end
    local first = lo
    -- last i with cell left < right
    lo, hi = first, fileCount - 1
    while lo < hi do
        local mid = math.floor((lo + hi + 1) / 2)
        if layoutX[mid] < right then lo = mid else hi = mid - 1 end
    end
    return first, lo
end

-- ── Animation constants ─────────────────────────────────────────────────────
local EDGE_ZONE_FRAC  = 0.15
local SCROLL_REF      = 200    -- reference scroll speed (px/s)
local EDGE_MIN_SPEED  = SCROLL_REF * 0.2   -- 40 px/s at zone start (20% of ref)
local EDGE_MAX_SPEED  = SCROLL_REF * 30    -- 6000 px/s at screen edge (30x ref)

-- ── Touch-style drag scroll (mobile finger-slide feel) ──────────────────────
-- Hold LMB anywhere on the strip and slide: content sticks to the finger
-- (offset += -deltaX). On release, the velocity measured over the last
-- ~90ms keeps it moving with exponential friction until it hard-stops at
-- the content bounds — the classic mobile carousel feel.
local DRAG_SLOP_PX    = 6.0   -- movement threshold before a press becomes a drag
local DRAG_RB_RANGE   = 120.0 -- rubber-band resistance span (px)
local VEL_WIN_SEC     = 0.09  -- velocity sample window (s) — iOS-style
local FLING_MIN_VEL   = 40.0  -- below this px/s, no fling (drop dead)
local FLING_RATE      = 2.6   -- velocity decay rate 1/s (total run ≈ v0/2.6 px)
local FLING_EPS_VEL   = 6.0   -- considered stopped below this px/s
local FLING_MAX_VEL   = 9000.0

-- ── i18n: register translations at load time ────────────────────────────────
-- Keys are Chinese (serves as fallback). Values are per-language.
local function regI18n()
    local langs = {
        en_US = {
            ["切换预览条"] = "Toggle Filmstrip",
            ["关闭预览条"] = "Close Filmstrip",
            ["缩小预览条缩略图"] = "Filmstrip Smaller",
            ["放大预览条缩略图"] = "Filmstrip Larger",
            ["复制文件"] = "Copy File",
            ["移入回收站"] = "Move to Recycle Bin",
            ["已复制"] = "Copied",
            ["复制失败"] = "Copy failed",
            ["已删除"] = "Moved to Recycle Bin",
            ["删除失败"] = "Delete failed",
            ["设为封面"] = "Set as Cover",
            ["已设为封面"] = "Cover set",
            ["设为封面失败"] = "Cover failed",
            ["排序方式"] = "Sort By",
            ["名称"] = "Name",
            ["时间"] = "Date",
            ["类型"] = "Type",
            ["大小"] = "Size",
            ["逆序"] = "Descending",
        },
        ja_JP = {
            ["切换预览条"] = "フィルムストリップ切替",
            ["关闭预览条"] = "フィルムストリップを閉じる",
            ["缩小预览条缩略图"] = "フィルムストリップ縮小",
            ["放大预览条缩略图"] = "フィルムストリップ拡大",
            ["复制文件"] = "ファイルをコピー",
            ["移入回收站"] = "ごみ箱に移動",
            ["已复制"] = "コピーしました",
            ["复制失败"] = "コピー失敗",
            ["已删除"] = "ゴミ箱に移動しました",
            ["删除失败"] = "削除失敗",
            ["设为封面"] = "表紙に設定",
            ["已设为封面"] = "表紙に設定しました",
            ["设为封面失败"] = "表紙設定失敗",
            ["排序方式"] = "並べ替え方法",
            ["名称"] = "名前",
            ["时间"] = "日付",
            ["类型"] = "種類",
            ["大小"] = "サイズ",
            ["逆序"] = "降順",
        },
        fr_FR = {
            ["切换预览条"] = "Bande de film",
            ["关闭预览条"] = "Fermer la bande",
            ["缩小预览条缩略图"] = "Réduire la bande",
            ["放大预览条缩略图"] = "Agrandir la bande",
            ["复制文件"] = "Copier le fichier",
            ["移入回收站"] = "Corbeille",
            ["已复制"] = "Copié",
            ["复制失败"] = "Échec de la copie",
            ["已删除"] = "Déplacé vers la corbeille",
            ["删除失败"] = "Échec de la suppression",
            ["设为封面"] = "Définir comme couverture",
            ["已设为封面"] = "Couverture définie",
            ["设为封面失败"] = "Échec de la couverture",
            ["排序方式"] = "Trier par",
            ["名称"] = "Nom",
            ["时间"] = "Date",
            ["类型"] = "Type",
            ["大小"] = "Taille",
            ["逆序"] = "Décroissant",
        },
        de_DE = {
            ["切换预览条"] = "Filmleiste",
            ["关闭预览条"] = "Filmleiste schließen",
            ["缩小预览条缩略图"] = "Filmleiste verkleinern",
            ["放大预览条缩略图"] = "Filmleiste vergrößern",
            ["复制文件"] = "Datei kopieren",
            ["移入回收站"] = "Papierkorb",
            ["已复制"] = "Kopiert",
            ["复制失败"] = "Kopieren fehlgeschlagen",
            ["已删除"] = "In den Papierkorb verschoben",
            ["删除失败"] = "Löschen fehlgeschlagen",
            ["设为封面"] = "Als Cover festlegen",
            ["已设为封面"] = "Cover festgelegt",
            ["设为封面失败"] = "Cover fehlgeschlagen",
            ["排序方式"] = "Sortieren nach",
            ["名称"] = "Name",
            ["时间"] = "Datum",
            ["类型"] = "Typ",
            ["大小"] = "Größe",
            ["逆序"] = "Absteigend",
        },
        es_ES = {
            ["切换预览条"] = "Banda de película",
            ["关闭预览条"] = "Cerrar banda",
            ["缩小预览条缩略图"] = "Reducir banda",
            ["放大预览条缩略图"] = "Ampliar banda",
            ["复制文件"] = "Copiar archivo",
            ["移入回收站"] = "Papelera",
            ["已复制"] = "Copiado",
            ["复制失败"] = "Copia fallida",
            ["已删除"] = "Movido a la papelera",
            ["删除失败"] = "Eliminación fallida",
            ["设为封面"] = "Establecer como portada",
            ["已设为封面"] = "Portada establecida",
            ["设为封面失败"] = "Error de portada",
            ["排序方式"] = "Ordenar por",
            ["名称"] = "Nombre",
            ["时间"] = "Fecha",
            ["类型"] = "Tipo",
            ["大小"] = "Tamaño",
            ["逆序"] = "Descendente",
        },
    }
    for lang, entries in pairs(langs) do
        for key, val in pairs(entries) do
            fcc.add_translation(lang, key, val)
        end
    end
end

-- ── State ───────────────────────────────────────────────────────────────────
M.visible       = false
M.scrollOffset  = 0
M.scrollTarget  = 0
M.hoveredIdx    = -1
M.hoverScale    = 0
M.currentScale  = 1.0
M.lastHoverIdx  = -1
M.edgeScrollSpeed = 0
M.lastTime      = 0
M.pendingZoom   = 0    -- 预设档缩放累计(Ctrl+Wheel / Ctrl+↑↓)
M.pendingZoomPx = 0    -- 像素步进缩放累计(Ctrl+Shift+Wheel, ±1px/格)
M.requestToggle = false
M.requestClose  = false
M.ctxAction     = nil
M.pendingNav    = nil
M.pendingDelete = nil   -- deferred: recycle + remove from list after ui_end
M.snapNext      = false -- snap scroll to target on next renderFilmstrip (prevents open-jump)

-- Touch-drag state (LMB slide with inertia; see constants above)
local drag = {
    active      = false,  -- LMB held and (possibly) dragging on the strip
    pressed     = false,  -- raw LMB down seen this session
    startX      = 0,      -- press position (screen px)
    startScroll = 0,      -- scrollTarget at press
    lastX       = 0,      -- previous sample position
    lastT       = 0,      -- previous sample time
    rbAmount    = 0,      -- current rubber-band offset (px, signed)
    justDragged = false,  -- released this frame after an actual drag (eat click)
    hist        = {},     -- position/time samples for release velocity
}
local flingVel = 0  -- inertial velocity (px/s, + = scroll right) while flinging
local rbEase   = false -- rubber-band snap-back in progress (offset out of bounds)

local function resetDragScroll()
    drag.pressed     = false
    drag.active      = false
    drag.justDragged = false
    drag.rbAmount    = 0
    drag.hist        = {}
    flingVel         = 0
    rbEase           = false
end

-- ── Video cover management ───────────────────────────────────────────────────
-- A video's cover IS its .fcc_cache/<video-stem>.jpg — the very same file
-- the C++ host (plugin_host.cpp) uses as the video thumbnail disk cache
-- (统一 JPEG: thumbCacheFind 只认 .jpg).
-- "Set as Cover" overwrites that jpg in place; the host's mtime check
-- (cacheTime >= videoTime) picks the new image up on the next thumbnail
-- request. No JSON mapping needed — the mapping is implicit.
M.pendingSetCover = nil  -- deferred: set video cover after ui_end

-- Video file extensions (lowercase, with dot)
local VIDEO_EXTS = {
    [".mp4"]=true, [".mkv"]=true, [".avi"]=true, [".mov"]=true,
    [".wmv"]=true, [".flv"]=true, [".webm"]=true, [".m4v"]=true,
    [".mpg"]=true, [".mpeg"]=true, [".ts"]=true, [".3gp"]=true,
}

-- Media extensions the C++ list may hold (imageExtensions + video + music).
-- Lua-side coarse filter: C++ addFile re-validates per current list mode
-- (musicOnly / clothOnly / MPV availability). Keep in sync with image_list.cpp.
local MEDIA_EXTS = {
    -- images
    [".jpg"]=true, [".jpeg"]=true, [".png"]=true, [".gif"]=true,
    [".webp"]=true, [".bmp"]=true, [".tga"]=true, [".tif"]=true,
    [".tiff"]=true, [".ico"]=true, [".svg"]=true, [".pcx"]=true,
    [".cur"]=true, [".ani"]=true, [".xcur"]=true, [".ora"]=true,
    [".fcc"]=true, [".avif"]=true, [".heic"]=true, [".heif"]=true,
    [".fbx"]=true,  -- FBX/glTF 3D 模型（缩略图=宿主软渲染首帧, 磁盘缓存 .fcc_cache）
    [".glb"]=true, [".gltf"]=true,  -- 与 C++ image_list 同步(走 FBX 查看管线)
    -- videos
    [".mp4"]=true, [".mkv"]=true, [".avi"]=true, [".mov"]=true,
    [".wmv"]=true, [".flv"]=true, [".webm"]=true, [".m4v"]=true,
    [".mpg"]=true, [".mpeg"]=true, [".ts"]=true, [".m2ts"]=true,
    [".3gp"]=true, [".vob"]=true, [".ogv"]=true, [".mts"]=true,
    -- music
    [".mp3"]=true, [".flac"]=true, [".wav"]=true, [".ogg"]=true,
    [".oga"]=true, [".m4a"]=true, [".aac"]=true, [".opus"]=true,
    [".wma"]=true, [".ape"]=true, [".mka"]=true, [".aiff"]=true,
    [".aif"]=true, [".amr"]=true, [".mid"]=true, [".midi"]=true,
    [".ac3"]=true, [".dts"]=true, [".alac"]=true, [".caf"]=true,
    [".cue"]=true,
}

local function isMediaPath(path)
    local ext = path:match("%.([^.]+)$")
    if not ext then return false end
    return MEDIA_EXTS["." .. ext:lower()] == true
end

-- Path normalization for equality (lowercase + forward slashes, no trailing).
-- C++ normPathKey uses weakly_canonical + backslash; Lua only needs a stable
-- in-memory key against ImageList sources built by this same helper.
local function normKey(path)
    local s = path:gsub("\\", "/"):lower()
    if #s > 1 and s:sub(-1) == "/" then s = s:sub(1, -2) end
    return s
end

local function isVideoPath(path)
    local ext = path:match("%.([^.]+)$")
    if not ext then return false end
    return VIDEO_EXTS["." .. ext:lower()] == true
end

-- 3D 模型（.fbx/.glb/.gltf, 走 FBX 查看管线, 与 C++ ImageList::isFbxFile 同集）
-- — 缩略图为宿主软渲染首帧（无 origW/origH 分辨率语义,
-- publishThumbReady 会把 origW 回填为渲染尺寸 → 悬停标签需特判不显示假分辨率）
local MODEL_EXTS = { ["fbx"]=true, ["glb"]=true, ["gltf"]=true }
local function isFbxPath(path)
    local ext = path:match("%.([^.]+)$")
    if not ext then return false end
    return MODEL_EXTS[ext:lower()] == true
end

-- 缩略图底部文字。多页文件(页条目 #pN)显示「文件名  页/总页」(#2945:
-- 逐页条目的分辨率无意义, 页码才是定位信息); 普通条目: 文件名 +
-- 音乐时长 / 3D模型(仅名, 宿主回填的是渲染尺寸) / 分辨率。
local function thumbLabelFor(path)
    local base, page = parsePageKey(path)
    local fname = (M.thumbs[path] and M.thumbs[path].fname)
        or base:match("[^/\\]+$") or base
    if page >= 0 then
        fname = base:match("[^/\\]+$") or base
        local total = pageTotals[base] or (page + 1)
        return string.format("%s  %d/%d", fname, page + 1, total)
    end
    local ht = M.thumbs[path]
    if fcc.viewer_get_is_music and fcc.viewer_get_is_music() then
        local dur = ht and ht.duration
        if dur and dur > 0 then
            local sec = math.floor(dur + 0.5)
            local h = math.floor(sec / 3600)
            local m = math.floor((sec % 3600) / 60)
            local s = sec % 60
            local durStr
            if h > 0 then
                durStr = string.format("%d:%02d:%02d", h, m, s)
            else
                durStr = string.format("%d:%02d", m, s)
            end
            return fname .. "  " .. durStr
        end
    elseif isFbxPath(base) then
        -- FBX 缩略图 origW/origH 是宿主回填的渲染尺寸, 非真实分辨率 — 只显示名
    elseif ht and ht.origW > 0 and ht.origH > 0 then
        return fname .. "  " .. ht.origW .. "x" .. ht.origH
    end
    return fname
end

-- Get directory from a path (handles both / and \)
local function getDir(path)
    local pos = path:match("^.*[\\/]")
    return pos and path:sub(1, pos:len() - 1) or ""
end

-- Get filename without extension from path
local function getStem(path)
    local fname = path:match("[^/\\]+$") or path
    return fname:gsub("%.[^.]+$", "")
end

-- (#2608) Get filename WITH extension from path — 封面缓存键用完整文件名,
-- 消除与同 stem 图片/sidecar 的碰撞
local function getBasename(path)
    return path:match("[^/\\]+$") or path
end

-- Logging helper
local function log(msg) fcc.log("[filmstrip] " .. tostring(msg)) end

-- Cover cache path for a video: {videoDir}/.fcc_cache/{完整文件名含扩展名}.jpg
-- Same naming scheme as the C++ host thumbnail disk cache (plugin_host.cpp
-- thumbCacheFind: 统一 JPEG, 只认 .jpg) — "Set as Cover" MUST write
-- the .jpg, so the host's mtime check (cacheTime >= videoTime) picks the new
-- cover up on the next thumbnail request.
-- (#2608) 键=完整文件名(含扩展名): 旧 {stem}.jpg 会与同 stem 的源目录真实
-- 图片及其 sidecar(.fcc.json/.history.json)碰撞(test.mp4 封面 ↔ test.jpg 图片)。
local function coverCachePath(videoPath, ext)
    local dir = getDir(videoPath)
    local base = getBasename(videoPath)
    if base == "" then return nil end
    local sep = dir:match("\\") and "\\" or "/"
    local e = ext or ".jpg"
    if dir == "" then return ".fcc_cache" .. sep .. base .. e end
    return dir .. sep .. ".fcc_cache" .. sep .. base .. e
end

-- Check if a video has a custom cover (.jpg only — 统一 JPEG)
local function hasCover(videoPath)
    local jpg = coverCachePath(videoPath, ".jpg")
    return jpg ~= nil and fcc.file_exists(jpg) == true
end

-- Thumbnail cache
M.thumbs     = {}
M.thumbOrder = {}
local THUMB_GPU_CAP = 220  -- GPU 缩略图上限（256² 很小）；过小会反复重解，极大拖慢
local lastThumbFolderSig = nil

local function freeThumbEntry(path, dropHost)
    local t = M.thumbs[path]
    if not t then return end
    if t.texId and t.texId > 0 and fcc.free_thumbnail then
        fcc.free_thumbnail(t.texId)
    end
    -- 仅在关条/换目录时 drop 主机缓存；滚动淘汰只放 GPU，避免立刻重解
    if dropHost and fcc.drop_thumbnail then fcc.drop_thumbnail(path) end
    M.thumbs[path] = nil
end

local function clearAllThumbs()
    for path, _ in pairs(M.thumbs) do
        freeThumbEntry(path, true)
    end
    M.thumbs = {}
    M.thumbOrder = {}
end

-- keepSet: path → true for currently visible/priority thumbs
local function trimThumbGpu(keepSet)
    keepSet = keepSet or {}
    while #M.thumbOrder > THUMB_GPU_CAP do
        local victim, victimIdx = nil, nil
        for i = 1, #M.thumbOrder do
            local p = M.thumbOrder[i]
            if not keepSet[p] then
                victim = p
                victimIdx = i
                break
            end
        end
        if not victim then
            victim = M.thumbOrder[1]
            victimIdx = 1
        end
        if not victim then break end
        freeThumbEntry(victim, false)
        table.remove(M.thumbOrder, victimIdx)
    end
end

-- Window geometry
local winX, winY = 0, 0
local winW, winH = 0, 0
local lastFileIdx  = -1
local lastFilePath = nil   -- Del 后下标常不变，需靠路径变化触发居中
local lastFileCount = -1
local lastLayoutFp = nil
local followCurrent = true   -- ←/→/Del 后跟焦；用户滚轮后取消
local suppressEdgeUntil = 0  -- 跟焦后短暂禁止边缘滚动，避免立刻把中心顶偏
local m_wasVisible = false
local lastScreenWidth = 0  -- track screen resize to trigger recenter

-- ── Editor session reconciliation ───────────────────────────────────────────
-- 编辑器退出后，将其存盘产物补进预览条列表（目录对账模式）：
--   1. 进入编辑器时对编辑源目录做基线快照 {name → size}
--   2. 退出时重列目录并对账：
--      • 新文件（不在基线）且不在列表 → fcc.add_file_to_list（C++ 再校验+重排）
--      • size 变化（覆盖已有文件 / 原位保存）→ 失效其缩略图 → 重新解码新内容
--   3. 好处：无需编辑器侧信号，外部工具存的新文件同样被收进来
local edSessionActive = false
local edSourcePath = nil
local edBaseline = nil   -- dir snapshot at editor entry: { [name] = size }
local edAddedCount = 0   -- last reconciliation: files added (debug)
-- v2 全异步会话：目录扫描走 fcc.async 协程（C++ http 工作线程执行），
-- UI 线程零阻塞。gen 会话代数在进入/退出时递增，作废在飞结果；
-- edReconcileActions 由 worker 协程产出、渲染线程每帧应用（host API
-- 全部回到渲染线程，执行上下文与旧同步实现一致）。
local edSessionGen = 0
local edReconcileActions = nil  -- pending actions from worker coroutine
local edReconcileDir = nil

local function isFccInternalName(name)
    local lower = name:lower()
    if lower == "fcc.jpg" or lower == ".fcc.json" or lower == ".icc.json" then
        return true
    end
    return lower:match("^%.fcc_") ~= nil  -- .fcc_cache/.fcc_cover_*/.fcc_bak...
end

-- 纯过滤：list_files 的 JSON → { [name] = size }（仅媒体文件）。
-- 无任何 host IO 调用（json_decode 为纯 C 解析），可在 worker 协程内执行。
local function snapshotFromJson(json)
    local snap = {}
    if not json or json == "" then return snap end
    local ok, items = pcall(fcc.json_decode, json)
    if not ok or type(items) ~= "table" then return snap end
    for _, it in ipairs(items) do
        local name = it and it.name
        if name and type(name) == "string" and name ~= "" and not it.isDir
           and isMediaPath(name) and not isFccInternalName(name) then
            snap[name] = it.size or 0
        end
    end
    return snap
end

-- 纯比对（worker 协程内执行，不碰 host API）：
-- now=退出时快照 base=进入时基线 known=渲染线程预建的已知列表键集。
-- 产出动作列表 { {op="add"|"refresh", full=path} }，由渲染线程应用。
local function buildReconcileActions(now, base, known, dir)
    local sep = dir:match("\\") and "\\" or "/"
    local actions = {}
    for name, size in pairs(now) do
        local baseSize = base[name]
        if baseSize == nil then
            -- New file since editor entry → add to list if not listed yet
            local full = dir .. sep .. name
            if not known[normKey(full)] then
                actions[#actions + 1] = { op = "add", full = full }
                known[normKey(full)] = true
            end
        elseif baseSize ~= size then
            -- Overwritten in place (or original source saved by editor)
            actions[#actions + 1] = { op = "refresh",
                                      full = dir .. sep .. name }
        end
    end
    return actions
end

-- 渲染线程应用对账动作（add_file_to_list / 缩略图失效 / 跟焦复位）
local function applyReconcileActions(actions, dir)
    if not actions then return end
    local added, refreshed = 0, 0
    for _, act in ipairs(actions) do
        if act.op == "add" then
            if fcc.add_file_to_list and fcc.add_file_to_list(act.full) then
                added = added + 1
            end
        elseif act.op == "refresh" then
            local full = act.full
            -- Invalidate GPU thumb + host cache → re-decode on next request
            if M.thumbs[full] then
                freeThumbEntry(full, true)
                for i = #M.thumbOrder, 1, -1 do
                    if M.thumbOrder[i] == full then
                        table.remove(M.thumbOrder, i)
                    end
                end
                refreshed = refreshed + 1
            end
        end
    end
    edAddedCount = added
    if added > 0 then
        -- fileCount 变化会经 fileChanged 跟焦重新居中；此处再强制一次，防止
        -- added 条目恰好插在当前项之前导致 curIdx 与 lastFileIdx 双双位移而未触发
        lastFileIdx = -1
        log("editorReconcile: added " .. added .. " refreshed " .. refreshed
            .. " file(s) in " .. dir)
    elseif refreshed > 0 then
        log("editorReconcile: refreshed " .. refreshed .. " thumb(s) in " .. dir)
    end
end

-- ── Utilities ───────────────────────────────────────────────────────────────
local function tr(key)  return fcc.tr(key) end

-- ── Thumbnail lifecycle ─────────────────────────────────────────────────────
-- Host pops highest priority first. priority ≈ 1e6 - distPx (center of strip wins).
-- Videos with a cover are served directly by the host's .fcc_cache disk cache
-- (cover jpg newer than video → cache hit), so no Lua-side redirection is needed.
-- 节流：已 requested 状态的项每 0.3s 才重新 request 一次（仅提升优先级），
-- 避免每帧对每个 pending 项都走 mutex+notify_all 路径。
local REQ_THROTTLE_SEC = 0.3

local function requestThumb(path, priority)
    priority = priority or 0
    local t = M.thumbs[path]
    if t then
        if t.state == "ready" and t.texId > 0 then return end
        if t.state == "requested" then
            -- 节流：距上次 request 不足 0.3s 且优先级未显著提升时跳过
            local now = fcc.ui_get_time()
            if (now - (t.reqTime or 0)) < REQ_THROTTLE_SEC then return end
            fcc.request_thumbnail(path, THUMB_REQ, priority)
            t.reqTime = now
            return
        end
        -- Failed entries: retry after 30s cooldown (was: never retried)
        if t.state == "failed" then
            local now = fcc.ui_get_time()
            if t.failTime and (now - t.failTime) < 30.0 then
                return  -- still cooling down
            end
            -- Cooldown expired → allow retry
            t.state = "requested"
            t.reqTime = now
            t.failTime = nil
            fcc.request_thumbnail(path, THUMB_REQ, priority)
            return
        end
    end
    M.thumbs[path] = { texId=0, w=0, h=0, origW=0, origH=0, duration=-1,
                       fname="", state="requested", reqTime=fcc.ui_get_time() }
    M.thumbOrder[#M.thumbOrder + 1] = path
    M.thumbs[path].fname = path:match("[^/\\]+$") or path
    fcc.request_thumbnail(path, THUMB_REQ, priority)
end

local MAX_POLL = 32  -- 每帧多上传一些，避免主机 ready 积压被 LRU 踢掉

local function pollOne(path, now)
    local t = M.thumbs[path]
    if not t or t.state ~= "requested" then return false end
    local texId, w, h, origW, origH, durationSec = fcc.poll_thumbnail(path)
    if texId and texId > 0 then
        t.texId = texId
        t.w = w
        t.h = h
        t.origW = origW or 0
        t.origH = origH or 0
        t.duration = durationSec or -1
        t.state = "ready"
        -- 移到 order 末尾，滚动淘汰优先踢最久未用的
        for i = #M.thumbOrder, 1, -1 do
            if M.thumbOrder[i] == path then
                table.remove(M.thumbOrder, i)
                break
            end
        end
        M.thumbOrder[#M.thumbOrder + 1] = path
        return true
    elseif now - (t.reqTime or 0) > 60.0 then
        t.state = "failed"
        t.failTime = now
        if fcc.drop_thumbnail then fcc.drop_thumbnail(path) end
    end
    return false
end

-- 只轮询本帧可见/优先路径，禁止扫整份 thumbOrder（大目录会越滚越卡）
local function pollThumbs(priorityPaths)
    local polled = 0
    local now = fcc.ui_get_time()
    if not priorityPaths then return end
    for i = 1, #priorityPaths do
        if polled >= MAX_POLL then break end
        local path = priorityPaths[i].path
        if path and pollOne(path, now) then polled = polled + 1 end
    end
end

-- Request missing thumbs; closer to strip center ⇒ higher host priority.
-- viewCenterX: content X of viewport center (same space as layoutX).
local function requestThumbsCenterFirst(i0, i1, fileCount, layoutX, layoutW, viewCenterX)
    i0 = math.max(0, i0)
    i1 = math.min(fileCount - 1, i1)
    if i1 < i0 then return {} end
    local items = {}
    local keepSet = {}
    for i = i0, i1 do
        local path = dispPath(i)
        if path and path ~= "" then
            keepSet[path] = true
            local t = M.thumbs[path]
            if not (t and t.state == "ready" and t.texId > 0) then
                local cw = (layoutW and layoutW[i]) or (THUMB() + THUMB_GAP)
                local cx = (layoutX and layoutX[i] or (i * cw)) + cw * 0.5
                local dist = math.abs(cx - viewCenterX)
                -- Integer priority: center ≈ 1e6, edges lower
                local pri = math.floor(1000000 - dist)
                items[#items + 1] = { path = path, dist = dist, idx = i, pri = pri }
            elseif t.state == "ready" and fcc.thumbnail_revision then
                -- (#2797) host 侧像素换代检测(旋转/特效/封面重建后 publish 新一代,
                -- poll 是 one-shot, ready 条目必须主动感知): 节流 0.5s/条目;
                -- seq>0 → 释放旧纹理转 requested, 由 pollThumbs 常规链取新像素
                -- (取走即删内存条目 → revision 归 0, 无刷新循环)。
                local nowR = fcc.ui_get_time()
                if (nowR - (t.revTime or 0)) >= 0.5 then
                    t.revTime = nowR
                    if fcc.thumbnail_revision(path) > 0 then
                        if t.texId > 0 then fcc.free_thumbnail(t.texId) end
                        M.thumbs[path] = { texId=0, w=0, h=0, origW=0, origH=0,
                                           duration=-1, fname=t.fname,
                                           state="requested", reqTime=nowR }
                    end
                end
            end
        end
    end
    for i = 1, #items do
        requestThumb(items[i].path, items[i].pri)
    end
    table.sort(items, function(a, b)
        if a.dist ~= b.dist then return a.dist < b.dist end
        return a.idx < b.idx
    end)
    trimThumbGpu(keepSet)
    return items
end

-- ── Deferred context-menu actions ───────────────────────────────────────────
-- copy_file_clip (clipboard) is fine mid-frame. delete (SHFileOperation)
-- must run after ui_end — shell APIs mid-ImGui deadlock the UI thread.
local function processContextAction()
    if not M.ctxAction then return end
    local act = M.ctxAction
    M.ctxAction = nil
    local fn = act.path:match("[^/\\]+$") or act.path
    if act.type == "copy_file_clip" then
        if fcc.clipboard_copy_file(act.path) then
            fcc.show_toast(tr("已复制") .. ": " .. fn)
        else
            fcc.show_toast(tr("复制失败"))
        end
    elseif act.type == "delete" then
        -- Defer recycle + unlist entirely to post-End
        M.pendingDelete = act.path
    end
end

-- ── Center-on-index ─────────────────────────────────────────────────────────
-- Scroll may go negative / past end so FIRST and LAST items can sit at viewport center.
local M_contentOffset       = 0  -- kept for draw formula compat (always 0 now)
local M_contentOffsetTarget = 0

local function itemCenterX(idx, layoutX, layoutW)
    return (layoutX[idx] or 0) + (layoutW[idx] or THUMB()) * 0.5
end

-- Scroll range that can place any item's center under the viewport midline.
local function scrollRange(fileCount, layoutX, layoutW, contentW)
    if fileCount <= 0 then return 0, 0 end
    local minOff = itemCenterX(0, layoutX, layoutW) - contentW * 0.5
    local maxOff = itemCenterX(fileCount - 1, layoutX, layoutW) - contentW * 0.5
    if maxOff < minOff then maxOff = minOff end
    return minOff, maxOff
end

local function clampScroll(v, minOff, maxOff)
    return math.max(minOff, math.min(maxOff, v))
end

local function centerOn(idx, fileCount, layoutX, layoutW, totalW)
    local contentW = winW - 2 * BAR_PAD
    M_contentOffsetTarget = 0
    if fileCount <= 0 or idx < 0 or idx >= fileCount then return end
    local minOff, maxOff = scrollRange(fileCount, layoutX, layoutW, contentW)
    M.scrollTarget = clampScroll(itemCenterX(idx, layoutX, layoutW) - contentW * 0.5, minOff, maxOff)
end

-- ── Frame-rate-independent smooth approach (ease-out, no bounce) ─────────────
-- Uses exponential decay: value = target + (current - target) * exp(-rate * dt)
-- Pure monotonic approach: NEVER overshoots, NEVER bounces.
-- rate=15 gives smooth fast landing: ~99% in 0.30s, ~99.9% in 0.45s
-- Higher rate = faster stop but slightly more abrupt landing.
-- Lower rate = smoother landing but slower convergence.
local SMOOTH_RATE = 15.0
local SMOOTH_MAX_STEP_FRAC = 0.40  -- max 40% of remaining distance per frame
                                   -- prevents visual jump when dt spikes (e.g.
                                   -- physics rebuild stalls the render thread)

local function smoothApproach(current, target, dt)
    local diff = target - current
    if math.abs(diff) < 0.5 then return target end
    local decay = math.exp(-SMOOTH_RATE * dt)
    -- Clamp decay to prevent excessive single-frame movement when dt spikes
    decay = math.max(1.0 - SMOOTH_MAX_STEP_FRAC, decay)
    return target + diff * decay
end

-- ── Render filmstrip ────────────────────────────────────────────────────────
local function renderFilmstrip()
    local fileCount = fcc.get_file_count()
    if fileCount <= 0 then
        resetDragScroll()  -- list emptied mid-drag → drop stale gesture state
        return
    end

    local curIdx  = fcc.get_current_file_index()
    local thumbSz = THUMB()
    local now     = fcc.ui_get_time()
    local dt      = M.lastTime > 0 and math.min(0.05, now - M.lastTime) or 0.016
    M.lastTime = now

    -- (#2923) 折叠视图: 显示条数/映射/当前显示位置(fileCount=宿主条目数)
    local _, dispN, dispCur = ensureDisplayMap(curIdx, fileCount)

    -- 注意：不在 buildLayout 之前做预估 prefetch（每帧调两次
    -- requestThumbsCenterFirst 会产生 ~100 次 mutex+notify_all/帧，
    -- 严重拖慢视频播放）。统一在布局构建后精确请求一次。
    local layoutX, layoutW, totalW, layoutFp = buildLayout(dispN, thumbSz)
    contentW = winW - 2 * BAR_PAD
    local minOff, maxOff = scrollRange(dispN, layoutX, layoutW, contentW)

    -- 跟焦：当前项变化，或跟焦中布局宽高比变了（缩略图陆续到位）都要重新居中并立刻对齐。
    -- 边缘滚动会在 centerOn 之后把 target 顶飞 → 「跳到奇怪位置」；跟焦后短暂禁用。
    -- 视频播放中：layoutChanged（缩略图陆续到位改变宽高比）不触发 re-center，
    -- 否则形成反馈循环：新缩略图→fingerprint变→re-center→scroll偏移→新项入可见区→更多请求→CPU更忙→更卡。
    local curPath = fcc.get_file_path(curIdx) or ""
    local fileChanged = curIdx ~= lastFileIdx or curPath ~= lastFilePath or dispN ~= lastFileCount
    local layoutChanged = layoutFp ~= lastLayoutFp
    -- 当前文件是视频且正在播放时，抑制 layoutChanged 触发的 re-center（仅 fileChanged 才跟焦）
    if layoutChanged and isVideoPath(curPath) and fcc.video_is_paused and not fcc.video_is_paused() then
        layoutChanged = false
    end
    if fileChanged then
        followCurrent = true
        lastFileIdx = curIdx
        lastFilePath = curPath
        lastFileCount = dispN
    end
    lastLayoutFp = layoutFp

    if followCurrent and (fileChanged or layoutChanged) then
        centerOn(dispCur, dispN, layoutX, layoutW, totalW)
        M.scrollOffset = M.scrollTarget
        M_contentOffset = M_contentOffsetTarget
        suppressEdgeUntil = now + 0.4
        flingVel = 0          -- programmatic re-center ends any fling
        rbEase   = false
        -- NOTE: an ACTIVE finger-drag intentionally wins over this re-center —
        -- block 1d below re-writes target/offset from the finger baseline the
        -- very same frame, so mid-drag file changes never yank the content.
    end

    -- NOTE: clamp is skipped while drag-scroll holds the strip out of bounds
    -- (rubber-band) — see 1d. rbEase lets the post-release snap-back ease in.
    if not drag.active and not rbEase then
        M.scrollTarget = clampScroll(M.scrollTarget, minOff, maxOff)
        M.scrollOffset = clampScroll(M.scrollOffset, minOff, maxOff)
    end

    -- 1b. Snap to target on first frame after open (prevents jump from stale position)
    if M.snapNext then
        M.snapNext = false
        M.scrollOffset = M.scrollTarget
        M_contentOffset = M_contentOffsetTarget
    end

    -- 1c. Wheel → scroll strip; Ctrl+Wheel → zoom only (no scroll / no edge-scroll).
    --     Ctrl+Shift+Wheel → 1像素步进微调缩略图尺寸(#12488)。
    local ctrlHeld = fcc.ui_key_ctrl and fcc.ui_key_ctrl() or false
    local shiftHeld = fcc.ui_key_shift and fcc.ui_key_shift() or false
    local wheelStep = thumbSz + THUMB_GAP
    if fcc.ui_is_window_hovered() and not drag.active then
        local wheel = fcc.ui_get_mouse_wheel and fcc.ui_get_mouse_wheel() or 0
        if wheel ~= 0 then
            if ctrlHeld then
                local dir = (wheel > 0) and 1 or -1
                if shiftHeld then
                    M.pendingZoomPx = M.pendingZoomPx + dir
                else
                    M.pendingZoom = M.pendingZoom + dir
                end
            else
                followCurrent = false -- 用户主动滚条，停止强制居中
                flingVel = 0          -- wheel interrupts any running fling
                rbEase   = false
                M.scrollTarget = clampScroll(M.scrollTarget - wheel * wheelStep * 3, minOff, maxOff)
                M.scrollOffset = M.scrollTarget
            end
        end
    end

    -- 1d. Touch-style drag scroll (mobile finger-slide feel)
    -- LMB press on strip → track movement; past DRAG_SLOP_PX the content sticks
    -- to the finger (with rubber-band resistance past bounds). Release with
    -- velocity → inertial fling (step 2b). Clicks (no drag) pass through.
    do
        local lmb = fcc.ui_mouse_down and fcc.ui_mouse_down(0) or false
        local winHovered = fcc.ui_is_window_hovered()
        local mouseX = fcc.ui_get_mouse_pos()
        if not drag.pressed and lmb and winHovered and not ctrlHeld then
            -- Press began on the strip this frame. Grabbing mid-fling or
            -- mid-rubber-band is allowed and feels responsive.
            drag.pressed     = true
            drag.active      = false
            drag.startX      = mouseX
            drag.startScroll = M.scrollTarget
            drag.lastX       = mouseX
            drag.lastT       = now
            drag.rbAmount    = 0
            drag.justDragged = false
            flingVel         = 0  -- a new press kills any running fling
            rbEase           = false
        end

        if drag.pressed then
            if not lmb then
                -- Release
                drag.pressed = false
                if drag.active then
                    drag.justDragged = true  -- eat the click that ends this drag
                    if drag.rbAmount ~= 0 then
                        -- Overscrolled at release: target snaps to the bound;
                        -- smoothApproach (step 3) eases offset home while the
                        -- clamp guard above stays open (rbEase).
                        M.scrollTarget = clampScroll(M.scrollTarget, minOff, maxOff)
                        flingVel = 0
                        rbEase   = true
                    else
                        -- Velocity over the trailing VEL_WIN_SEC sample window.
                        -- A finger that stopped >window before release flings
                        -- nothing (finger-hold stiction, like mobile lists).
                        local h = drag.hist
                        local n = #h
                        if now - drag.lastT > VEL_WIN_SEC then
                            flingVel = 0
                        elseif n >= 2 and (h[n].t - h[1].t) > 0.008 then
                            -- finger right (x↑) → content right (offset↓) → v<0
                            flingVel = -(h[n].x - h[1].x) / (h[n].t - h[1].t)
                        else
                            flingVel = 0
                        end
                        if math.abs(flingVel) < FLING_MIN_VEL then flingVel = 0
                        else flingVel = math.max(-FLING_MAX_VEL, math.min(FLING_MAX_VEL, flingVel))
                        end
                    end
                end
                drag.active  = false
                drag.rbAmount = 0
            else
                local totalDx = mouseX - drag.startX

                if not drag.active then
                    if math.abs(totalDx) > DRAG_SLOP_PX then
                        drag.active = true
                        followCurrent = false  -- user takes over; stop forced centering
                        -- Rebase at activation from the VISUAL offset: grabbing
                        -- mid-spring-back must continue from what's on screen,
                        -- not from target — and pre-slop micro-moves neither
                        -- jump the content nor pollute the velocity window
                        drag.startX      = mouseX
                        drag.startScroll = M.scrollOffset
                        drag.lastX       = mouseX
                        drag.lastT       = now
                        drag.hist        = {}
                        flingVel         = 0
                        rbEase           = false
                    end
                end

                if drag.active then
                    -- Push sample into the ring (kept small: ≤ ~16 @60fps/90ms)
                    drag.hist[#drag.hist + 1] = { x = mouseX, t = now }
                    while #drag.hist > 1 and now - drag.hist[1].t > VEL_WIN_SEC do
                        table.remove(drag.hist, 1)
                    end

                    local raw = drag.startScroll - (mouseX - drag.startX)
                    local clamped = clampScroll(raw, minOff, maxOff)
                    local over = raw - clamped
                    if over ~= 0 then
                        -- Rubber-band: resisted stretch past bounds (iOS style)
                        local sign = over > 0 and 1 or -1
                        local stretch = DRAG_RB_RANGE
                            * (1.0 - math.exp(-math.abs(over) / DRAG_RB_RANGE))
                        drag.rbAmount = sign * stretch
                        M.scrollTarget = clamped + drag.rbAmount
                    else
                        drag.rbAmount = 0
                        M.scrollTarget = raw
                    end
                    M.scrollOffset = M.scrollTarget  -- finger-follow: no easing lag
                end

                drag.lastX = mouseX
                drag.lastT = now
            end
        end
        -- rbEase closes once both target and offset are back in bounds
        if rbEase and math.abs(M.scrollTarget - clampScroll(M.scrollTarget, minOff, maxOff)) < 0.5
           and math.abs(M.scrollOffset - clampScroll(M.scrollOffset, minOff, maxOff)) < 0.5 then
            rbEase = false
        end
    end

    -- 2. Progressive edge scroll (off while Ctrl held / 刚跟焦后 / 拖动中 / 惯性中)
    if M.edgeScrollSpeed ~= 0 and not ctrlHeld and now >= suppressEdgeUntil
       and not drag.active and flingVel == 0 then
        followCurrent = false
        M.scrollTarget = clampScroll(M.scrollTarget + M.edgeScrollSpeed * dt, minOff, maxOff)
    end

    -- 2b. Inertial fling after drag release (mobile momentum scrolling)
    if not drag.pressed and flingVel ~= 0 and not rbEase then
        followCurrent = false
        M.scrollTarget = M.scrollTarget + flingVel * dt
        flingVel = flingVel * math.exp(-FLING_RATE * dt)
        -- Hit a bound → hard stop (mobile lists stop dead at the end, no bounce)
        if M.scrollTarget <= minOff then
            M.scrollTarget = minOff
            flingVel = 0
        elseif M.scrollTarget >= maxOff then
            M.scrollTarget = maxOff
            flingVel = 0
        end
        if math.abs(flingVel) < FLING_EPS_VEL then flingVel = 0 end
    end

    -- 3. Frame-rate-independent smooth scroll.
    M.scrollOffset = smoothApproach(M.scrollOffset, M.scrollTarget, dt)
    M_contentOffset = 0

    -- 4. Hover / 当前项放大动画
    local hoverRate = 14.88
    local targetHover = (M.hoveredIdx >= 0) and 1.0 or 0.0
    M.hoverScale = targetHover + (M.hoverScale - targetHover) * math.exp(-hoverRate * dt)
    if math.abs(targetHover - M.hoverScale) < 0.01 then M.hoverScale = targetHover end
    -- 当前文件始终放大；←/→ 切换时从 0 弹到满缩放
    if M.currentScale == nil then M.currentScale = 1.0 end
    if fileChanged then M.currentScale = 0.15 end
    local targetCur = 1.0
    M.currentScale = targetCur + (M.currentScale - targetCur) * math.exp(-hoverRate * dt)
    if math.abs(targetCur - M.currentScale) < 0.01 then M.currentScale = targetCur end

    -- 5. Soft shadow background (WindowBg is fully clear; we paint the fade)
    drawBarBackground(winW, winH)

    -- 6. Content origin — use fixed BAR_PAD instead of ImGui cursor pos.
    local orgX = BAR_PAD
    local orgY = BAR_PAD

    -- 7. Vertical layout
    local contentH   = winH - 2 * BAR_PAD
    local baseBottom = orgY + contentH - math.floor(thumbSz * 0.15)

    -- 8. Visible range (variable cell widths)
    local firstVisible, lastVisible = findVisibleRange(
        layoutX, layoutW, dispN, M.scrollOffset, winW, thumbSz)

    -- 9. Request / poll — AFTER scroll settle; center of strip = highest priority
    do
        local viewCenterX = M.scrollOffset - M_contentOffset + contentW * 0.5
        local pri = requestThumbsCenterFirst(
            firstVisible - 3, lastVisible + 3, dispN,
            layoutX, layoutW, viewCenterX)
        pollThumbs(pri)
    end

    -- 10. Render thumbnails (no borders — clean Picasa style)
    --     当前项放大居中（←/→ 跟焦）；悬停同倍率。
    local THUMB_ZOOM = 1.33  -- 当前项与悬停共用
    M.hoveredIdx = -1

    local function drawThumb(i, scale)
        local path = dispPath(i)
        if not path or path == "" then return end

        local cellW = layoutW[i]
        local centerX = layoutX[i] + cellW * 0.5 - M.scrollOffset + orgX + M_contentOffset
        if centerX < -cellW * 2 or centerX > winW + cellW * 2 then return end

        local iw, ih = thumbDrawSize(path, thumbSz, scale)
        iw = math.floor(iw + 0.5)
        ih = math.floor(ih + 0.5)

        local dx = math.floor(centerX - iw * 0.5)
        local dy = math.floor(baseBottom - ih)

        fcc.ui_set_cursor_pos(dx, dy)
        local clicked   = fcc.ui_invisible_button("##thumb_" .. i, iw, ih)
        local hovered   = fcc.ui_is_item_hovered()
        local dClicked  = fcc.ui_is_item_double_clicked()

        if hovered then
            M.hoveredIdx   = i
            M.lastHoverIdx = i
        end

        if fcc.ui_begin_popup_context_item("##ctx_" .. i) then
            -- 页条目(#pN)右键操作按物理文件执行(复制/删除作用于源文件)
            local physPath = parsePageKey(path)
            if fcc.ui_menu_item(tr("复制文件"), nil, false, true) then
                M.ctxAction = {type="copy_file_clip", path=physPath}
            end
            if fcc.ui_menu_item(tr("移入回收站"), nil, false, true) then
                M.ctxAction = {type="delete", path=physPath}
            end
            -- (#12470) 排序子菜单：当前模式/逆序激活项右侧画矢量对勾
            -- (宿主 ui_draw_item_checkmark — RenderCheckMark 同款纯矢量
            -- 绘制, 不依赖字体字形, 任意语言/字体环境渲染一致)。
            -- 列表物理重排(当前项锚定) → 胶片条/图片预读/视频预读邻居
            -- 判断全部跟随新序(宿主 setSortMode 统一实现)。
            if fcc.ui_begin_menu and fcc.sort_file_list
               and fcc.get_file_sort_spec then
                if fcc.ui_begin_menu(tr("排序方式"), true) then
                    local mode, asc = fcc.get_file_sort_spec()
                    local items = {
                        { tr("名称"), 0 }, { tr("时间"), 1 },
                        { tr("类型"), 2 }, { tr("大小"), 3 },
                    }
                    for _, it in ipairs(items) do
                        if fcc.ui_menu_item(it[1], nil, false, true) then
                            fcc.sort_file_list(it[2], asc)
                        end
                        if mode == it[2] and fcc.ui_draw_item_checkmark then
                            fcc.ui_draw_item_checkmark()
                        end
                    end
                    if fcc.ui_menu_item(tr("逆序"), nil, false, true) then
                        fcc.sort_file_list(mode, not asc)  -- 切换方向
                    end
                    if (not asc) and fcc.ui_draw_item_checkmark then
                        fcc.ui_draw_item_checkmark()
                    end
                    fcc.ui_end_menu()
                end
            end
            fcc.ui_end_popup()
        end

        local t = M.thumbs[path]
        if t and t.state == "ready" and t.texId > 0 and iw > 0 and ih > 0 then
            fcc.ui_set_cursor_pos(dx, dy)
            fcc.ui_image(t.texId, iw, ih)
        else
            local lbl = (t and t.state == "failed") and "X" or ". . ."
            local tw, th = fcc.ui_calc_text_size(lbl)
            fcc.ui_set_cursor_pos(
                math.floor(centerX - tw * 0.5),
                math.floor(dy + ih * 0.5 - th * 0.5))
            fcc.ui_text_colored(C.tDim[1], C.tDim[2], C.tDim[3], C.tDim[4], lbl)
        end

        if clicked or dClicked then
            -- A just-finished drag is not a click — eat the trailing click
            -- (mobile apps never activate items when a gesture ends on them)
            if not drag.justDragged then
                -- 存宿主 viewer 索引(折叠视图跨帧稳定), 消费端 navigate_to 直用
                M.pendingNav = { idx = dispMap[i + 1], fileCount = dispN }
            end
        end
    end

    local curScale = 1.0 + (THUMB_ZOOM - 1.0) * (M.currentScale or 1.0)
    local hoverScaleDraw = 1.0 + (THUMB_ZOOM - 1.0) * M.hoverScale
    local hoverIdx = M.lastHoverIdx

    -- Pass 1: 普通项（不含当前、不含悬停）
    for i = firstVisible, lastVisible do
        if i ~= dispCur and i ~= hoverIdx then
            drawThumb(i, 1.0)
        end
    end
    -- Pass 2: 当前项放大置顶（跟焦已居中）
    if dispCur >= firstVisible and dispCur <= lastVisible then
        local sc = curScale
        if hoverIdx == dispCur then
            sc = math.max(curScale, hoverScaleDraw)
        end
        drawThumb(dispCur, sc)
    end
    -- Pass 3: 悬停项置顶（若不是当前项）
    if hoverIdx >= firstVisible and hoverIdx <= lastVisible and hoverIdx ~= dispCur then
        drawThumb(hoverIdx, hoverScaleDraw)
    end
    -- Drag-release frame is over: subsequent clicks are genuine again
    drag.justDragged = false

    -- 11. Progressive edge scroll (any multi-item strip can overscroll to center ends)
    --      Disabled while LMB drag-scroll is engaged — finger wins.
    M.edgeScrollSpeed = 0
    if fcc.ui_is_window_hovered() and maxOff > minOff and not drag.pressed then
        local edgeW = math.floor(winW * EDGE_ZONE_FRAC)
        local mouseX = fcc.ui_get_mouse_pos()
        local localX = mouseX - winX

        if localX < edgeW then
            local ratio = 1.0 - (localX / edgeW)
            M.edgeScrollSpeed = -(EDGE_MIN_SPEED + (EDGE_MAX_SPEED - EDGE_MIN_SPEED) * ratio)
        elseif localX > winW - edgeW then
            local ratio = (localX - (winW - edgeW)) / edgeW
            M.edgeScrollSpeed = EDGE_MIN_SPEED + (EDGE_MAX_SPEED - EDGE_MIN_SPEED) * ratio
        end
    end

    -- 10b. Hover label below thumbnail
    if M.hoveredIdx >= 0 then
        local hoverPath = dispPath(M.hoveredIdx)   -- (#2923) 显示域→path 映射
        if hoverPath and hoverPath ~= "" then
            local hcw = layoutW[M.hoveredIdx] or thumbSz
            local hCenterX = (layoutX[M.hoveredIdx] or 0) + hcw * 0.5
                - M.scrollOffset + orgX + M_contentOffset

            local leftMost, rightMost = nil, nil
            for i = firstVisible, lastVisible do
                local cw = layoutW[i]
                local cx = layoutX[i] + cw * 0.5 - M.scrollOffset + orgX + M_contentOffset
                local half = cw * 0.5
                if cx + half > 0 and cx - half < winW then
                    if not leftMost then leftMost = i end
                    rightMost = i
                end
            end
            local atEdgeThumb = (M.hoveredIdx == leftMost) or (M.hoveredIdx == rightMost)
            local isScrolling = M.edgeScrollSpeed ~= 0
                or math.abs(M.scrollOffset - M.scrollTarget) > 0.5

            local displayText
            if isScrolling and atEdgeThumb then
                displayText = string.format("%d/%d", M.hoveredIdx + 1, dispN)
            else
                displayText = thumbLabelFor(hoverPath)
            end

            local tw, th = fcc.ui_calc_text_size(displayText)
            local labelY = math.floor(baseBottom + 2)
            local labelX = math.floor(hCenterX - tw * 0.5)
            local minX = BAR_PAD
            local maxX = winW - BAR_PAD - tw
            if maxX < minX then
                labelX = minX
            else
                labelX = math.max(minX, math.min(maxX, labelX))
            end
            fcc.ui_set_cursor_pos(labelX, labelY)
            fcc.ui_text_colored(0.85, 0.85, 0.90, 1.0, displayText)
        end
    end

    -- 10c. (#2945) 当前显示页面的底部文字常驻 — 多页文件的页码是持续有效
    --      的定位信息，不随鼠标离开预览条而隐藏（悬停同一项时已绘制，跳过）。
    if dispCur >= firstVisible and dispCur <= lastVisible and dispCur ~= M.hoveredIdx then
        local cp = dispPath(dispCur)
        if cp and cp ~= "" and select(2, parsePageKey(cp)) >= 0 then
            local ccw = layoutW[dispCur] or thumbSz
            local cCenterX = (layoutX[dispCur] or 0) + ccw * 0.5
                - M.scrollOffset + orgX + M_contentOffset
            local text = thumbLabelFor(cp)
            local tw = fcc.ui_calc_text_size(text)
            local lx = math.floor(cCenterX - tw * 0.5)
            local minX, maxX = BAR_PAD, winW - BAR_PAD - tw
            lx = (maxX < minX) and minX or math.max(minX, math.min(maxX, lx))
            fcc.ui_set_cursor_pos(lx, math.floor(baseBottom + 2))
            fcc.ui_text_colored(0.85, 0.85, 0.90, 1.0, text)
        end
    end

    -- 12. Decay hover
    if M.hoveredIdx < 0 then
        M.lastHoverIdx = -1
    end

    -- 13. Deferred context-menu actions
    processContextAction()
end

-- ── (#12470) RMB capture (事件系统) ─────────────────────────────────────
-- 预览条可见时经 fcc.events 以 capture 认领条内右键(矩形=条窗口矩形):
-- 宿主跳过主图片右键菜单/软体冲量(否则与 ImGui 层缩略图弹窗同帧竞争
-- 弹窗栈, 谁后开谁在顶 → "随机"弹出其一)。capture 只消费宿主输入,
-- 不碰 ImGui io 队列 — 缩略图右键菜单仍由 BeginPopupContextItem 正常弹出。
-- 矩形随条几何变化(Ctrl+↑↓缩放/分辨率切换), set_rect 动态更新免重订阅。
local rmbCapId   = nil
local rmbCapRect = nil

local function rmbCaptureAvail()
    return fcc.events and fcc.events.on and fcc.events.off and fcc.events.set_rect
end

-- rect 参数为 nil → 注销; 否则确保订阅存在且矩形同步
local function updateRmbCapture(x, y, w, h)
    if not rmbCaptureAvail() then return end
    if x then
        if not rmbCapId then
            rmbCapId = fcc.events.on("mouse", function() end, {
                capture = true,
                buttons = { 2 },  -- 事件系统鼠标键位: 0=左 1=中 2=右
                rect = { x = x, y = y, w = w, h = h },
            })
            if rmbCapId then
                rmbCapRect = { x, y, w, h }
                log("rmbCapture on #" .. tostring(rmbCapId)
                    .. " rect=" .. x .. "," .. y .. " " .. w .. "x" .. h)
            end
        elseif rmbCapRect[1] ~= x or rmbCapRect[2] ~= y
            or rmbCapRect[3] ~= w or rmbCapRect[4] ~= h then
            fcc.events.set_rect(rmbCapId, x, y, w, h)
            rmbCapRect = { x, y, w, h }
        end
    elseif rmbCapId then
        fcc.events.off(rmbCapId)
        log("rmbCapture off #" .. tostring(rmbCapId))
        rmbCapId = nil
        rmbCapRect = nil
    end
end

-- ── Main render entry ───────────────────────────────────────────────────────
local function renderUI()
    if M.requestToggle then
        M.requestToggle = false
        M.visible = not M.visible
        if M.visible then
            fcc.set_fullscreen_ui(true)
            m_wasVisible = true
            lastFileIdx = -1
            M.snapNext = true   -- centerOn will set target; we snap after it
        else
            fcc.set_fullscreen_ui(false)
            m_wasVisible = false
            clearAllThumbs()
            resetDragScroll()
        end
    end

    if M.requestClose then
        M.requestClose = false
        if M.visible then
            M.visible = false
            fcc.set_fullscreen_ui(false)
            m_wasVisible = false
            clearAllThumbs()
            resetDragScroll()   -- drop any mid-flight fling / rubber-band state
        end
    end

    -- 缩略图尺寸变化 → 条几何(可变宽布局随高度缩放)同步重算
    local function applyThumbResize(oldSz)
        local newSz = THUMB()
        if oldSz ~= newSz and oldSz > 0 then
            local ratio = newSz / oldSz
            M.scrollTarget = M.scrollTarget * ratio
            M.scrollOffset = M.scrollOffset * ratio
            flingVel = flingVel * ratio
            rbEase = false
            lastFileIdx = -1  -- re-clamp / re-center with new layout next frame
        end
    end

    if M.pendingZoom ~= 0 then
        local oldSz = THUMB()
        thumbIdx = math.max(1, math.min(#ThumbSizes, thumbIdx + M.pendingZoom))
        thumbFineSz = 0   -- 预设档缩放放弃连续像素尺寸(回到档位)
        M.pendingZoom = 0
        applyThumbResize(oldSz)
    end
    if M.pendingZoomPx ~= 0 then
        local oldSz = THUMB()
        local cur = thumbFineSz > 0 and thumbFineSz or ThumbSizes[thumbIdx]
        thumbFineSz = math.max(THUMB_MIN, math.min(THUMB_REQ, cur + M.pendingZoomPx))
        M.pendingZoomPx = 0
        applyThumbResize(oldSz)
    end


    -- Deferred set-cover: grab video frame → downscale → overwrite the video's
    -- .fcc_cache/<stem>.jpg (same file as the host's thumbnail disk cache;
    -- 统一 JPEG, .avif 遗留缓存同步清理).
    -- MUST run before M.visible check — user may trigger "设为封面" while filmstrip is closed.
    -- grab_video_frame runs on render thread (we're inside on_render callback).
    -- 3D模型(.fbx/.glb/.gltf)路径不在此消费 — 离屏重渲耗时长(GPU两遍渲染),
    -- 由下方 fcc.on_update worker线程处理(#2636), 避免阻塞渲染主线程。
    if M.pendingSetCover and not isFbxPath(M.pendingSetCover) then
        local videoPath = M.pendingSetCover
        M.pendingSetCover = nil
        local ok, err = pcall(function()
            if not fcc.grab_video_frame then
                log("setCover: grab_video_frame API not available")
                fcc.show_toast(tr("设为封面失败"))
                return
            end
            local px, fw, fh = fcc.grab_video_frame()
            if not px or fw <= 0 or fh <= 0 then
                log("setCover: grab_video_frame failed fw=" .. tostring(fw) .. " fh=" .. tostring(fh))
                fcc.show_toast(tr("设为封面失败"))
                return
            end
            log("setCover: grabbed " .. fw .. "x" .. fh .. " (" .. #px .. " bytes)")

            -- Downscale to 256px max via nearest sampling
            local coverMaxDim = 256
            local scale = math.min(coverMaxDim / fw, coverMaxDim / fh, 1.0)
            local targetW = math.max(1, math.floor(fw * scale + 0.5))
            local targetH = math.max(1, math.floor(fh * scale + 0.5))

            local rows = {}
            for ty = 0, targetH - 1 do
                local srcY = math.floor((ty + 0.5) / scale)
                if srcY >= fh then srcY = fh - 1 end
                local rowBase = srcY * fw * 4 + 1  -- 1-based for Lua string
                local pixels = {}
                for tx = 0, targetW - 1 do
                    local srcX = math.floor((tx + 0.5) / scale)
                    if srcX >= fw then srcX = fw - 1 end
                    local off = rowBase + srcX * 4
                    pixels[#pixels + 1] = px:sub(off, off + 3)
                end
                rows[#rows + 1] = table.concat(pixels)
            end
            local coverData = table.concat(rows)

            -- Overwrite the cover in .fcc_cache — 统一 JPEG（宿主缩略图
            -- 磁盘缓存 thumbCacheFind 只认 .jpg）。写 .jpg 成功后删除
            -- .avif 防残留遮蔽。
            local jpgPath = coverCachePath(videoPath, ".jpg")
            if not jpgPath then
                log("setCover: cannot derive cover path for " .. videoPath)
                fcc.show_toast(tr("设为封面失败"))
                return
            end
            if not fcc.create_dir(getDir(jpgPath)) then
                log("setCover: create_dir failed for " .. getDir(jpgPath))
                fcc.show_toast(tr("设为封面失败"))
                return
            end
            local savedPath
            if fcc.save_image(jpgPath, coverData, targetW, targetH, "jpeg", 90) then
                savedPath = jpgPath
                -- 清理 .avif 遗留封面防残留遮蔽
                local oldAvif = coverCachePath(videoPath, ".avif")
                if oldAvif and fcc.file_exists(oldAvif) then fcc.delete_file(oldAvif) end
            else
                log("setCover: save_image failed (jpeg)")
                fcc.show_toast(tr("设为封面失败"))
                return
            end

            log("setCover: " .. targetW .. "x" .. targetH .. " -> " .. savedPath)

            -- 刷新资源管理器缩略图 — Windows thumbcache 按源文件
            -- mtime/size 签名缓存, 侧车封面更新打不穿(UPDATEITEM 无效,
            -- 源 mtime 前进 2s 才有效); 宿主同步对齐封面 mtime 防重生成覆盖。
            if fcc.shell_refresh_thumbnail then
                local r = fcc.shell_refresh_thumbnail(videoPath, savedPath)
                if not r then log("setCover: shell_refresh_thumbnail failed") end
            end

            -- Invalidate old thumbnail so the next request re-reads the new cover
            -- (host disk cache: jpg mtime >= video mtime → cache hit with new image)
            local oldEntry = M.thumbs[videoPath]
            if oldEntry then
                if oldEntry.texId and oldEntry.texId > 0 then fcc.free_thumbnail(oldEntry.texId) end
                M.thumbs[videoPath] = nil
            end
            if fcc.drop_thumbnail then fcc.drop_thumbnail(videoPath) end

            fcc.show_toast(tr("已设为封面"))
        end)
        if not ok then
            log("setCover ERROR: " .. tostring(err))
            fcc.show_toast(tr("设为封面失败"))
        end
    end

    -- 编辑模式: 暂停预览条渲染（但不改变 visible 状态，退出编辑后自动恢复）
    -- 会话跟踪（全异步）：进入时 worker 协程扫目录建基线；退出时 worker
    -- 协程扫描+比对产出动作，渲染线程下一帧应用。UI 线程绝不碰磁盘 IO
    -- （同步扫描 3868 条目在弱机上曾阻塞 18.5s → 编辑器"卡死"真凶）。
    local editorActive = fcc.config_get("__editor_active", "bool")
    -- 应用上一会话遗留的对账动作（host API 全在渲染线程执行）
    if edReconcileActions then
        local acts, d = edReconcileActions, edReconcileDir
        edReconcileActions = nil
        edReconcileDir = nil
        applyReconcileActions(acts, d or "")
    end
    if editorActive and not edSessionActive then
        edSessionActive = true
        edSessionGen = edSessionGen + 1
        edSourcePath = fcc.viewer_get_current_source and
                       fcc.viewer_get_current_source() or nil
        edAddedCount = 0
        edBaseline = nil
        local d
        if edSourcePath and edSourcePath ~= "" then d = getDir(edSourcePath) end
        if d and d ~= "" then
            local gen = edSessionGen
            log("editor session start: " .. edSourcePath .. " (baseline pending)")
            fcc.async(function()
                local json, err = fcc.list_files_async(d)
                -- 过期会话/已退出 → 丢弃（worker 持渲染锁读写全局，线程安全）
                if gen ~= edSessionGen or not edSessionActive then return end
                if not json then
                    log("editor baseline failed: " .. tostring(err))
                    return
                end
                local snap = snapshotFromJson(json)
                if gen ~= edSessionGen or not edSessionActive then return end
                edBaseline = snap
                local nBase = 0
                for _ in pairs(snap) do nBase = nBase + 1 end
                log("editor baseline ready: " .. nBase .. " media entries")
            end)
        else
            log("editor session start: " .. tostring(edSourcePath)
                .. " (no dir)")
        end
    elseif not editorActive and edSessionActive then
        edSessionActive = false
        edSessionGen = edSessionGen + 1  -- 作废可能在飞的基线快照
        local base, srcPath = edBaseline, edSourcePath
        edSourcePath = nil
        edBaseline = nil
        -- 基线未就绪（秒进秒出）或无目录 → 跳过对账（下次退出兜底）
        if srcPath and srcPath ~= "" and base then
            local d = getDir(srcPath)
            if d ~= "" then
                -- 渲染线程同步建 known（内存 O(n)，无磁盘 IO）
                local known = {}
                local n = fcc.get_file_count()
                for i = 0, n - 1 do
                    local p = fcc.get_file_path(i)
                    if p and p ~= "" then known[normKey(p)] = true end
                end
                local gen = edSessionGen
                fcc.async(function()
                    local json = fcc.list_files_async(d)
                    if not json then
                        log("editorReconcile: rescan failed")
                        return
                    end
                    if gen ~= edSessionGen then return end
                    local now = snapshotFromJson(json)
                    if gen ~= edSessionGen then return end
                    local actions = buildReconcileActions(now, base, known, d)
                    if gen ~= edSessionGen then return end
                    if #actions > 0 then
                        edReconcileActions = actions
                        edReconcileDir = d
                    end
                end)
            end
        end
    end
    if editorActive then
        if m_wasVisible then
            m_wasVisible = false
            fcc.set_fullscreen_ui(false)
        end
        updateRmbCapture(nil)  -- 条暂停渲染, 释放右键capture
        return
    end
    -- 编辑器刚关闭且预览条仍可见: 恢复全屏UI
    if M.visible and not m_wasVisible then
        fcc.set_fullscreen_ui(true)
        m_wasVisible = true
    end

    if not M.visible then
        if m_wasVisible then
            m_wasVisible = false
            fcc.set_fullscreen_ui(false)
            clearAllThumbs()
        end
        updateRmbCapture(nil)  -- 条隐藏, 释放右键capture
        return
    end

    local fileCount = fcc.get_file_count()
    -- 换文件夹时清空缩略图。勿把 fileCount 算进签名：Del 每次都会变，
    -- 误清全部缩略图 → 布局先按默认比例居中，图回来后宽度变了就偏到奇怪位置。
    do
        local p0 = fcc.get_file_path(0) or ""
        local dir = p0:match("^(.*)[/\\]") or p0
        local sig = dir
        if lastThumbFolderSig ~= sig then
            if lastThumbFolderSig then
                clearAllThumbs()
                lastFileIdx = -1
                lastFilePath = nil
                lastFileCount = -1
            end
        end
        lastThumbFolderSig = sig
    end

    local sw, sh = fcc.viewer_get_screen_size()
    if sw < 100 then sw = 1920 end
    if sh < 100 then sh = 1080 end
    -- Detect screen resize → force recenter
    if sw ~= lastScreenWidth then
        lastScreenWidth = sw
        lastFileIdx = -1
    end
    local bh = BAR_H()
    winW = sw
    winH = bh

    -- WindowBg fully clear — body + soft top fade painted in drawBarBackground
    fcc.ui_push_style_color(COL_WindowBg, C.barBg[1], C.barBg[2], C.barBg[3], 0.0)
    fcc.ui_push_style_color(COL_PopupBg, 0.110, 0.110, 0.122, 0.98)
    fcc.ui_push_style_color(COL_Border, 0.0, 0.0, 0.0, 0.0)
    fcc.ui_push_style_var_float(SVAR_WindowRounding, 0.0)
    fcc.ui_push_style_var_float(SVAR_WindowBorderSize, 0.0)
    fcc.ui_push_style_var_vec2(SVAR_WindowPadding, BAR_PAD, BAR_PAD)
    fcc.ui_push_style_var_vec2(SVAR_ItemSpacing, 0, 0)

    -- 窗口标题 "Filmstrip##explorer" 经宿主 cb_ui_begin 转译为
    -- "<显示名>###explorer"，该 ID 后缀是宿主媒体面板分层的定位键
    -- (src/video_control_panel.cpp mediaPanelLayerAgainstFilmstrip)，改名需同步。
    local open = fcc.ui_begin("Filmstrip##explorer", 0, sh - bh, sw, bh, WIN_FLAGS)
    if not open then
        M.visible = false
        fcc.set_fullscreen_ui(false)
        m_wasVisible = false
        updateRmbCapture(nil)  -- 窗口关闭, 释放右键capture
        fcc.ui_pop_style_var(4)
        fcc.ui_pop_style_color(3)
        return
    end

    fcc.ui_set_window_pos(0, sh - bh)
    fcc.ui_set_window_size(sw, bh)
    winX, winY = fcc.ui_get_window_pos()
    winW, winH = fcc.ui_get_window_size()
    updateRmbCapture(winX, winY, winW, winH)  -- (#12470) 认领条内右键

    -- Push UI font so all text in the filmstrip uses the user-configured font + size
    fcc.ui_push_font()
    local ok, err = pcall(renderFilmstrip)
    fcc.ui_pop_font()
    if not ok then log("RENDER ERROR: " .. tostring(err)) end

    -- Close ImGui frame FIRST, then do navigation
    fcc.ui_end()
    fcc.ui_pop_style_var(4)
    fcc.ui_pop_style_color(3)

    -- Deferred navigation (after ui_end to avoid blocking ImGui)
    -- Use absolute index navigation to avoid race conditions where
    -- currentIndex hasn't been updated yet (e.g. during async image load).
    -- navigate_to stores deferredNavigateAbs which is consumed next frame.
    if M.pendingNav then
        local nav = M.pendingNav
        M.pendingNav = nil
        fcc.navigate_to(nav.idx)
        -- Do NOT call centerOn here — navigate_to changes curIdx,
        -- which triggers centerOn next frame via the curIdx~=lastFileIdx check.
        lastFileIdx = -1  -- force centerOn next frame
    end

    -- Deferred delete: recycle bin + remove from list (after ui_end)
    if M.pendingDelete then
        local dpath = M.pendingDelete
        M.pendingDelete = nil
        local fn = dpath:match("[^/\\]+$") or dpath
        if fcc.delete_file(dpath) then
            fcc.show_toast(tr("已删除") .. ": " .. fn)
            local result = fcc.remove_file_from_list(dpath)
            if result == 1 then
                -- List empty — C++ already set shouldExit, just clean up UI
                M.visible = false
                fcc.set_fullscreen_ui(false)
                m_wasVisible = false
            else
                -- Force recenter on new current file next frame
                lastFileIdx = -1
            end
        else
            fcc.show_toast(tr("删除失败"))
        end
    end

end

-- ===========================================================================
-- Register i18n translations + keybinds
-- ===========================================================================
regI18n()

fcc.register_keybind("toggle_explorer",   "切换预览条",         "插件",
    257, 0, "Enter",   function() M.requestToggle = true end)
fcc.register_keybind("explorer_close",    "关闭预览条",         "插件",
    256, 0, "Escape",  function() M.requestClose = true end)
fcc.register_keybind("explorer_zoom_out", "缩小预览条缩略图",    "插件",
    264, 1, "Ctrl+↓",  function() if M.visible then M.pendingZoom = -1 end end)
fcc.register_keybind("explorer_zoom_in",  "放大预览条缩略图",    "插件",
    265, 1, "Ctrl+↑",  function() if M.visible then M.pendingZoom = 1 end end)

-- Main context menu — label translated by settings_ui.cpp _()
fcc.register_menu_item("切换预览条", function() M.requestToggle = true end)

-- "Set as Cover" — placed after "截屏录屏" in the context menu.
-- visible when current file is a video (frame grab) or a 3D model
-- (.fbx/.glb/.gltf — current-view offline re-render, #2636); same guard
-- as the click handler / Shift+F11 hotkey below (no filmstrip-open requirement).
fcc.register_menu_item("设为封面", function()
    local src = fcc.viewer_get_current_source and fcc.viewer_get_current_source() or ""
    if src == "" then return end
    if not isVideoPath(src) and not isFbxPath(src) then return end
    M.pendingSetCover = src
end, "截屏录屏", function()
    -- visible callback: only show for video / 3D model files
    local src = fcc.viewer_get_current_source and fcc.viewer_get_current_source() or ""
    return src ~= "" and (isVideoPath(src) or isFbxPath(src))
end)

-- "Set as Cover" hotkey — Shift+F11 (rebindable in the 键鼠设置 UI).
-- Same guards as the context-menu click handler (current file must be a
-- video / 3D model); works even with the filmstrip closed — renderUI (video)
-- and on_update (3D model) process pendingSetCover BEFORE the M.visible
-- check by design.
-- Key codes match keybind_system.cpp: F11=300, BIND_MOD_SHIFT=2.
fcc.register_keybind("set_video_cover", "设为封面", "插件",
    300, 2, "Shift+F11", function()
        local src = fcc.viewer_get_current_source and fcc.viewer_get_current_source() or ""
        if src == "" then return end
        if not isVideoPath(src) and not isFbxPath(src) then return end
        M.pendingSetCover = src
    end)

fcc.on_render(function() renderUI() end)

-- ── (#2636) 3D模型「设为封面」— worker线程消费 ─────────────────────────────
-- 视频截帧是内存拷贝(快, renderUI主线程即可); 3D模型当前视角需两遍GPU离屏
-- 渲染(fbx.render_view, 数十~数百毫秒) — 放 on_update(worker线程)处理,
-- 不阻塞渲染主线程(on_render跳帧机制兜底, lua互斥锁串行化无竞态)。
-- 结果与视频设为封面同款: 覆盖 .fcc_cache/<完整文件名>.jpg(统一JPEG) +
-- 清.avif遗留 + shell缩略图刷新 + 内存缩略图缓存失效。
fcc.on_update(function()
    if not M.pendingSetCover then return end
    local src = M.pendingSetCover
    if not isFbxPath(src) then return end   -- 视频路径由 renderUI 消费
    M.pendingSetCover = nil
    local ok, err = pcall(function()
        local tmpPng = coverCachePath(src, ".setcover.tmp.png")
        if not tmpPng or not fcc.create_dir(getDir(tmpPng)) then
            log("setCoverModel: cannot derive/create cover dir for " .. src)
            fcc.show_toast(tr("设为封面失败"))
            return
        end
        -- 当前视角(相机/动画时刻/PBR/清屏色)离屏重渲 → 临时PNG
        -- path=源一致性校验: 处理前已切走(查看器换了内容)则拒绝, 防错配
        local r = fcc.rpc("fbx", "render_view",
                          { path_out = tmpPng, path = src })
        local decoded = false
        if r and r.ok and not r.error then
            local px, w, h = fcc.decode_image(tmpPng, 0)
            if px and w and w > 0 and h and h > 0 then
                decoded = true
                local jpgPath = coverCachePath(src, ".jpg")
                if jpgPath and fcc.save_image(jpgPath, px, w, h, "jpeg", 90) then
                    -- 清理 .avif 遗留封面防残留遮蔽
                    local oldAvif = coverCachePath(src, ".avif")
                    if oldAvif and fcc.file_exists(oldAvif) then fcc.delete_file(oldAvif) end
                    if fcc.shell_refresh_thumbnail then
                        if not fcc.shell_refresh_thumbnail(src, jpgPath) then
                            log("setCoverModel: shell_refresh_thumbnail failed")
                        end
                    end
                    -- 内存缩略图缓存失效(下一次请求重读新封面)
                    local oldEntry = M.thumbs[src]
                    if oldEntry then
                        if oldEntry.texId and oldEntry.texId > 0 then
                            fcc.free_thumbnail(oldEntry.texId)
                        end
                        M.thumbs[src] = nil
                    end
                    if fcc.drop_thumbnail then fcc.drop_thumbnail(src) end
                    log("setCoverModel: " .. w .. "x" .. h .. " -> " .. jpgPath)
                    fcc.show_toast(tr("已设为封面"))
                end
            end
        end
        if fcc.file_exists(tmpPng) then fcc.delete_file(tmpPng) end
        if not decoded then
            log("setCoverModel: render_view/decode failed: " ..
                tostring(r and (r.error or r.ok)))
            fcc.show_toast(tr("设为封面失败"))
        end
    end)
    if not ok then
        log("setCoverModel ERROR: " .. tostring(err))
        fcc.show_toast(tr("设为封面失败"))
    end
end)

-- ── Debug interface ─────────────────────────────────────────────────────────
M._debug = function()
    local nt, nr = 0, 0
    for _, t in pairs(M.thumbs) do
        nt = nt + 1
        if t.state == "ready" then nr = nr + 1 end
    end
    -- 当前视频缩略图状态 + 封面缓存文件状态（验证设为封面后使用封面图）
    local src = fcc.viewer_get_current_source and fcc.viewer_get_current_source() or ""
    local cur = M.thumbs[src]
    local curInfo = "none"
    if cur then
        curInfo = tostring(cur.state)
    end
    local coverInfo = "none"
    if src ~= "" then
        local jpg = coverCachePath(src, ".jpg")
        if jpg then
            coverInfo = (fcc.file_exists(jpg) and "jpg" or "no-jpg") .. "|" .. jpg
        end
    end
    return string.format(
        "visible=%s fileCount=%d curIdx=%d scroll=%.0f/%.0f cOff=%.0f/%.0f thumbs=%d/%d thumbSize=%d hovered=%d edgeSpeed=%.0f req=%s cover=%s edited=%s/added=%d",
        tostring(M.visible), fcc.get_file_count(), fcc.get_current_file_index(),
        M.scrollOffset, M.scrollTarget, M_contentOffset, M_contentOffsetTarget,
        nr, nt, THUMB(), M.hoveredIdx, M.edgeScrollSpeed, curInfo, coverInfo,
        tostring(edSessionActive), edAddedCount)
end
filmstrip_debug = M._debug

log("Filmstrip v11 loaded. Enter=toggle Esc=close Wheel/Drag=scroll (drag has inertia) Ctrl+Wheel/↑↓=zoom Ctrl+Shift+Wheel=±1px微调 Click=navigate Right-click=menu")
