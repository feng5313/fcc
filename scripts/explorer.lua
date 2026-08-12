-- ===========================================================================
-- explorer.lua v9 — Picasa-style Bottom Filmstrip for fcc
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
local THUMB_REQ  = ThumbSizes[#ThumbSizes]  -- 256
local THUMB_GAP  = 4
local BAR_PAD    = 8
local MAX_ASPECT = 2.5  -- cap ultra-wide so panoramas don't dominate the strip
local function THUMB()  return ThumbSizes[thumbIdx] end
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

-- Prefix layout: layoutX[i]=cell left, layoutW[i]=cell width, totalW=sum.
-- Cache by (fileCount, thumbSz, aspectFingerprint) — avoid O(N) every frame.
local layoutCache = { n = -1, sz = -1, fp = "", x = nil, w = nil, total = 0 }
local function layoutFingerprint(fileCount)
    -- Sample ready thumbs' aspects; changes when new thumbs arrive near viewport
    local bits = {}
    local step = math.max(1, math.floor(fileCount / 64))
    for i = 0, fileCount - 1, step do
        local path = fcc.get_file_path(i)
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
        local path = fcc.get_file_path(i)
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

-- ── i18n: register translations at load time ────────────────────────────────
-- Keys are Chinese (serves as fallback). Values are per-language.
local function regI18n()
    local langs = {
        en_US = {
            ["切换预览条"] = "Toggle Filmstrip",
            ["关闭预览条"] = "Close Filmstrip",
            ["缩小预览条缩略图"] = "Filmstrip Smaller",
            ["放大预览条缩略图"] = "Filmstrip Larger",
            ["复制路径"] = "Copy Path",
            ["复制到..."] = "Copy To...",
            ["移入回收站"] = "Move to Recycle Bin",
            ["路径已复制"] = "Path copied",
            ["复制失败"] = "Copy failed",
            ["已复制到"] = "Copied to",
            ["已删除"] = "Moved to Recycle Bin",
            ["删除失败"] = "Delete failed",
            ["设为封面"] = "Set as Cover",
            ["已设为封面"] = "Cover set",
            ["设为封面失败"] = "Cover failed",
        },
        ja_JP = {
            ["切换预览条"] = "フィルムストリップ切替",
            ["关闭预览条"] = "フィルムストリップを閉じる",
            ["缩小预览条缩略图"] = "フィルムストリップ縮小",
            ["放大预览条缩略图"] = "フィルムストリップ拡大",
            ["复制路径"] = "パスをコピー",
            ["复制到..."] = "コピー先...",
            ["移入回收站"] = "ごみ箱に移動",
            ["路径已复制"] = "パスをコピーしました",
            ["复制失败"] = "コピー失敗",
            ["已复制到"] = "コピーしました",
            ["已删除"] = "ゴミ箱に移動しました",
            ["删除失败"] = "削除失敗",
            ["设为封面"] = "表紙に設定",
            ["已设为封面"] = "表紙に設定しました",
            ["设为封面失败"] = "表紙設定失敗",
        },
        fr_FR = {
            ["切换预览条"] = "Bande de film",
            ["关闭预览条"] = "Fermer la bande",
            ["缩小预览条缩略图"] = "Réduire la bande",
            ["放大预览条缩略图"] = "Agrandir la bande",
            ["复制路径"] = "Copier le chemin",
            ["复制到..."] = "Copier vers...",
            ["移入回收站"] = "Corbeille",
            ["路径已复制"] = "Chemin copié",
            ["复制失败"] = "Échec de la copie",
            ["已复制到"] = "Copié vers",
            ["已删除"] = "Déplacé vers la corbeille",
            ["删除失败"] = "Échec de la suppression",
            ["设为封面"] = "Définir comme couverture",
            ["已设为封面"] = "Couverture définie",
            ["设为封面失败"] = "Échec de la couverture",
        },
        de_DE = {
            ["切换预览条"] = "Filmleiste",
            ["关闭预览条"] = "Filmleiste schließen",
            ["缩小预览条缩略图"] = "Filmleiste verkleinern",
            ["放大预览条缩略图"] = "Filmleiste vergrößern",
            ["复制路径"] = "Pfad kopieren",
            ["复制到..."] = "Kopieren nach...",
            ["移入回收站"] = "Papierkorb",
            ["路径已复制"] = "Pfad kopiert",
            ["复制失败"] = "Kopieren fehlgeschlagen",
            ["已复制到"] = "Kopiert nach",
            ["已删除"] = "In den Papierkorb verschoben",
            ["删除失败"] = "Löschen fehlgeschlagen",
            ["设为封面"] = "Als Cover festlegen",
            ["已设为封面"] = "Cover festgelegt",
            ["设为封面失败"] = "Cover fehlgeschlagen",
        },
        es_ES = {
            ["切换预览条"] = "Banda de película",
            ["关闭预览条"] = "Cerrar banda",
            ["缩小预览条缩略图"] = "Reducir banda",
            ["放大预览条缩略图"] = "Ampliar banda",
            ["复制路径"] = "Copiar ruta",
            ["复制到..."] = "Copiar a...",
            ["移入回收站"] = "Papelera",
            ["路径已复制"] = "Ruta copiada",
            ["复制失败"] = "Copia fallida",
            ["已复制到"] = "Copiado a",
            ["已删除"] = "Movido a la papelera",
            ["删除失败"] = "Eliminación fallida",
            ["设为封面"] = "Establecer como portada",
            ["已设为封面"] = "Portada establecida",
            ["设为封面失败"] = "Error de portada",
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
M.pendingZoom   = 0
M.requestToggle = false
M.requestClose  = false
M.ctxAction     = nil
M.pendingNav    = nil
M.pendingDelete = nil   -- deferred: recycle + remove from list after ui_end
M.pendingCopyFile = nil -- deferred: save-as dialog after ui_end
M.snapNext      = false -- snap scroll to target on next renderFilmstrip (prevents open-jump)

-- ── Video cover management ───────────────────────────────────────────────────
-- videoCovers: { videoPath → coverPath } — persistent mapping stored in .fcc_covers.json
-- coverDir: directory of current covers.json (tracked to reload on directory change)
M.videoCovers   = {}
M.coverDir      = nil
M.pendingSetCover = nil  -- deferred: set video cover after ui_end

-- Video file extensions (lowercase, with dot)
local VIDEO_EXTS = {
    [".mp4"]=true, [".mkv"]=true, [".avi"]=true, [".mov"]=true,
    [".wmv"]=true, [".flv"]=true, [".webm"]=true, [".m4v"]=true,
    [".mpg"]=true, [".mpeg"]=true, [".ts"]=true, [".3gp"]=true,
}

local function isVideoPath(path)
    local ext = path:match("%.([^.]+)$")
    if not ext then return false end
    return VIDEO_EXTS["." .. ext:lower()] == true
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

-- Logging helper (must be defined before loadCovers/saveCovers which use it)
local function log(msg) fcc.log("[filmstrip] " .. tostring(msg)) end

-- Load .fcc_covers.json for the given directory
local function loadCovers(dir)
    M.videoCovers = {}
    M.coverDir = dir
    if not dir or dir == "" then return end
    local jsonPath = dir .. "/.fcc_covers.json"
    local content = fcc.read_file(jsonPath)
    if not content then return end
    local data = fcc.json_decode(content)
    if type(data) ~= "table" then return end
    -- Use the same separator as dir (Windows = \, others = /)
    local sep = dir:match("\\") and "\\" or "/"
    local count = 0
    for videoName, coverName in pairs(data) do
        M.videoCovers[dir .. sep .. videoName] = dir .. sep .. coverName
        count = count + 1
    end
    log("Loaded " .. count .. " video covers from " .. jsonPath)
end

-- Save .fcc_covers.json for the current coverDir
local function saveCovers()
    if not M.coverDir or M.coverDir == "" then return end
    local jsonPath = M.coverDir .. "/.fcc_covers.json"
    -- Build filename-only mapping from full paths
    local data = {}
    for videoPath, coverPath in pairs(M.videoCovers) do
        local videoName = videoPath:match("[^/\\]+$") or videoPath
        local coverName = coverPath:match("[^/\\]+$") or coverPath
        -- Only include covers in current directory
        if getDir(videoPath) == M.coverDir then
            data[videoName] = coverName
        end
    end
    local jsonStr = fcc.json_encode(data)
    fcc.write_file(jsonPath, jsonStr)
end

-- Check if a video path has a custom cover and return the cover path
local function getCoverPath(videoPath)
    return M.videoCovers[videoPath]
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
    if dropHost and fcc.drop_thumbnail then fcc.drop_thumbnail(t.reqPath or path) end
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

-- ── Utilities ───────────────────────────────────────────────────────────────
local function tr(key)  return fcc.tr(key) end

-- ── Thumbnail lifecycle ─────────────────────────────────────────────────────
-- Host pops highest priority first. priority ≈ 1e6 - distPx (center of strip wins).
-- For videos with custom covers, the cover image path is used instead of the
-- video path so the host decodes a JPEG (fast) instead of extracting a video frame.
local function requestThumb(path, priority)
    priority = priority or 0
    -- Check if this video has a custom cover image
    local requestPath = path
    if isVideoPath(path) then
        local coverPath = getCoverPath(path)
        if coverPath and fcc.file_exists(coverPath) then
            requestPath = coverPath
        end
    end
    local t = M.thumbs[path]
    if t then
        if t.state == "ready" and t.texId > 0 then return end
        if t.state == "requested" then
            fcc.request_thumbnail(requestPath, THUMB_REQ, priority)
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
            fcc.request_thumbnail(requestPath, THUMB_REQ, priority)
            return
        end
    end
    M.thumbs[path] = { texId=0, w=0, h=0, origW=0, origH=0, duration=-1,
                       fname="", state="requested", reqTime=fcc.ui_get_time(),
                       reqPath=requestPath }
    M.thumbOrder[#M.thumbOrder + 1] = path
    M.thumbs[path].fname = path:match("[^/\\]+$") or path
    fcc.request_thumbnail(requestPath, THUMB_REQ, priority)
end

local MAX_POLL = 32  -- 每帧多上传一些，避免主机 ready 积压被 LRU 踢掉

local function pollOne(path, now)
    local t = M.thumbs[path]
    if not t or t.state ~= "requested" then return false end
    local pollPath = t.reqPath or path
    local texId, w, h, origW, origH, durationSec = fcc.poll_thumbnail(pollPath)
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
        if fcc.drop_thumbnail then fcc.drop_thumbnail(pollPath) end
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
        local path = fcc.get_file_path(i)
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
-- copy_path is fine mid-frame. copy_file (save dialog) and delete (SHFileOperation)
-- must run after ui_end — shell APIs mid-ImGui deadlock the UI thread.
local function processContextAction()
    if not M.ctxAction then return end
    local act = M.ctxAction
    M.ctxAction = nil
    local fn = act.path:match("[^/\\]+$") or act.path
    if act.type == "copy_path" then
        fcc.clipboard_copy_text(act.path)
        fcc.show_toast(tr("路径已复制") .. ": " .. fn)
    elseif act.type == "copy_file" then
        -- Defer file dialog to post-End
        M.pendingCopyFile = act.path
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
    if fileCount <= 0 then return end

    local curIdx  = fcc.get_current_file_index()
    local thumbSz = THUMB()
    local now     = fcc.ui_get_time()
    local dt      = M.lastTime > 0 and math.min(0.05, now - M.lastTime) or 0.016
    M.lastTime = now

    -- Prefetch visible ±8（竖屏缩略图窄，同屏条目多，带宽略加大）
    local contentW = winW - 2 * BAR_PAD
    do
        local estCw = thumbSz + THUMB_GAP
        local viewCenterX = M.scrollOffset - M_contentOffset + contentW * 0.5
        local estFirst = math.max(0, math.floor(M.scrollOffset / estCw) - 8)
        local estLast  = math.min(fileCount - 1, math.ceil((M.scrollOffset + winW) / estCw) + 8)
        local pri = requestThumbsCenterFirst(estFirst, estLast, fileCount, nil, nil, viewCenterX)
        pollThumbs(pri)
    end

    local layoutX, layoutW, totalW, layoutFp = buildLayout(fileCount, thumbSz)
    contentW = winW - 2 * BAR_PAD
    local minOff, maxOff = scrollRange(fileCount, layoutX, layoutW, contentW)

    -- 跟焦：当前项变化，或跟焦中布局宽高比变了（缩略图陆续到位）都要重新居中并立刻对齐。
    -- 边缘滚动会在 centerOn 之后把 target 顶飞 → 「跳到奇怪位置」；跟焦后短暂禁用。
    local curPath = fcc.get_file_path(curIdx) or ""
    local fileChanged = curIdx ~= lastFileIdx or curPath ~= lastFilePath or fileCount ~= lastFileCount
    local layoutChanged = layoutFp ~= lastLayoutFp
    if fileChanged then
        followCurrent = true
        lastFileIdx = curIdx
        lastFilePath = curPath
        lastFileCount = fileCount
    end
    lastLayoutFp = layoutFp

    if followCurrent and (fileChanged or layoutChanged) then
        centerOn(curIdx, fileCount, layoutX, layoutW, totalW)
        M.scrollOffset = M.scrollTarget
        M_contentOffset = M_contentOffsetTarget
        suppressEdgeUntil = now + 0.4
    end

    M.scrollTarget = clampScroll(M.scrollTarget, minOff, maxOff)
    M.scrollOffset = clampScroll(M.scrollOffset, minOff, maxOff)

    -- 1b. Snap to target on first frame after open (prevents jump from stale position)
    if M.snapNext then
        M.snapNext = false
        M.scrollOffset = M.scrollTarget
        M_contentOffset = M_contentOffsetTarget
    end

    -- 1c. Wheel → scroll strip; Ctrl+Wheel → zoom only (no scroll / no edge-scroll).
    local ctrlHeld = fcc.ui_key_ctrl and fcc.ui_key_ctrl() or false
    local wheelStep = thumbSz + THUMB_GAP
    if fcc.ui_is_window_hovered() then
        local wheel = fcc.ui_get_mouse_wheel and fcc.ui_get_mouse_wheel() or 0
        if wheel ~= 0 then
            if ctrlHeld then
                M.pendingZoom = M.pendingZoom + ((wheel > 0) and 1 or -1)
            else
                followCurrent = false -- 用户主动滚条，停止强制居中
                M.scrollTarget = clampScroll(M.scrollTarget - wheel * wheelStep * 3, minOff, maxOff)
            end
        end
    end

    -- 2. Progressive edge scroll (off while Ctrl held / 刚跟焦后)
    if M.edgeScrollSpeed ~= 0 and not ctrlHeld and now >= suppressEdgeUntil then
        followCurrent = false
        M.scrollTarget = clampScroll(M.scrollTarget + M.edgeScrollSpeed * dt, minOff, maxOff)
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
        layoutX, layoutW, fileCount, M.scrollOffset, winW, thumbSz)

    -- 9. Request / poll — AFTER scroll settle; center of strip = highest priority
    do
        local viewCenterX = M.scrollOffset - M_contentOffset + contentW * 0.5
        local pri = requestThumbsCenterFirst(
            firstVisible - 3, lastVisible + 3, fileCount,
            layoutX, layoutW, viewCenterX)
        pollThumbs(pri)
    end

    -- 10. Render thumbnails (no borders — clean Picasa style)
    --     当前项放大居中（←/→ 跟焦）；悬停同倍率。
    local THUMB_ZOOM = 1.33  -- 当前项与悬停共用
    M.hoveredIdx = -1

    local function drawThumb(i, scale)
        local path = fcc.get_file_path(i)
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
            if fcc.ui_menu_item(tr("复制路径"), nil, false, true) then
                M.ctxAction = {type="copy_path", path=path}
            end
            if fcc.ui_menu_item(tr("复制到..."), nil, false, true) then
                M.ctxAction = {type="copy_file", path=path}
            end
            if fcc.ui_menu_item(tr("移入回收站"), nil, false, true) then
                M.ctxAction = {type="delete", path=path}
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
            M.pendingNav = { idx = i, fileCount = fileCount }
        end
    end

    local curScale = 1.0 + (THUMB_ZOOM - 1.0) * (M.currentScale or 1.0)
    local hoverScaleDraw = 1.0 + (THUMB_ZOOM - 1.0) * M.hoverScale
    local hoverIdx = M.lastHoverIdx

    -- Pass 1: 普通项（不含当前、不含悬停）
    for i = firstVisible, lastVisible do
        if i ~= curIdx and i ~= hoverIdx then
            drawThumb(i, 1.0)
        end
    end
    -- Pass 2: 当前项放大置顶（跟焦已居中）
    if curIdx >= firstVisible and curIdx <= lastVisible then
        local sc = curScale
        if hoverIdx == curIdx then
            sc = math.max(curScale, hoverScaleDraw)
        end
        drawThumb(curIdx, sc)
    end
    -- Pass 3: 悬停项置顶（若不是当前项）
    if hoverIdx >= firstVisible and hoverIdx <= lastVisible and hoverIdx ~= curIdx then
        drawThumb(hoverIdx, hoverScaleDraw)
    end

    -- 11. Progressive edge scroll (any multi-item strip can overscroll to center ends)
    M.edgeScrollSpeed = 0
    if fcc.ui_is_window_hovered() and maxOff > minOff then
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
        local hoverPath = fcc.get_file_path(M.hoveredIdx)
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
                displayText = string.format("%d/%d", M.hoveredIdx + 1, fileCount)
            else
                local ht = M.thumbs[hoverPath]
                local fname = (ht and ht.fname) or hoverPath:match("[^/\\]+$") or hoverPath
                displayText = fname
                local isMusic = fcc.viewer_get_is_music and fcc.viewer_get_is_music()
                if isMusic then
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
                        displayText = fname .. "  " .. durStr
                    end
                elseif ht and ht.origW > 0 and ht.origH > 0 then
                    displayText = fname .. "  " .. ht.origW .. "x" .. ht.origH
                end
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

    -- 12. Decay hover
    if M.hoveredIdx < 0 then
        M.lastHoverIdx = -1
    end

    -- 13. Deferred context-menu actions
    processContextAction()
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
        end
    end

    if M.requestClose then
        M.requestClose = false
        if M.visible then
            M.visible = false
            fcc.set_fullscreen_ui(false)
            m_wasVisible = false
            clearAllThumbs()
        end
    end

    if M.pendingZoom ~= 0 then
        local oldSz = THUMB()
        thumbIdx = math.max(1, math.min(#ThumbSizes, thumbIdx + M.pendingZoom))
        M.pendingZoom = 0
        local newSz = THUMB()
        if oldSz ~= newSz and oldSz > 0 then
            -- Variable-width layout scales with thumb height — rescale scroll
            local ratio = newSz / oldSz
            M.scrollTarget = M.scrollTarget * ratio
            M.scrollOffset = M.scrollOffset * ratio
            lastFileIdx = -1  -- re-clamp / re-center with new layout next frame
        end
    end

    -- Deferred set-cover: grab video frame → downscale → save JPEG → update mapping
    -- MUST run before M.visible check — user may trigger "设为封面" while filmstrip is closed.
    -- grab_video_frame runs on render thread (we're inside on_render callback).
    if M.pendingSetCover then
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

            -- Save as JPEG (no file extension to avoid ImageList pickup)
            local dir = getDir(videoPath)
            local stem = getStem(videoPath):gsub('[\\/:*?"<>|]', '_')
            local sep = dir:match("\\") and "\\" or "/"
            local coverPath = (dir ~= "" and dir .. sep or "") .. ".fcc_cover_" .. stem

            log("setCover: " .. targetW .. "x" .. targetH .. " -> " .. coverPath)
            if not fcc.save_image(coverPath, coverData, targetW, targetH, "jpeg", 90) then
                log("setCover: save_image failed")
                fcc.show_toast(tr("设为封面失败"))
                return
            end

            -- Update cover mapping + persist
            M.videoCovers[videoPath] = coverPath
            saveCovers()

            -- Invalidate old thumbnail so next request uses the new cover
            local oldEntry = M.thumbs[videoPath]
            if oldEntry then
                if oldEntry.texId and oldEntry.texId > 0 then fcc.free_thumbnail(oldEntry.texId) end
                if oldEntry.reqPath and fcc.drop_thumbnail then fcc.drop_thumbnail(oldEntry.reqPath) end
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
    local editorActive = fcc.config_get("__editor_active", "bool")
    if editorActive then
        if m_wasVisible then
            m_wasVisible = false
            fcc.set_fullscreen_ui(false)
        end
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
            -- (Re)load video covers for the directory
            loadCovers(dir)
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

    local open = fcc.ui_begin("Filmstrip##explorer", 0, sh - bh, sw, bh, WIN_FLAGS)
    if not open then
        M.visible = false
        fcc.set_fullscreen_ui(false)
        m_wasVisible = false
        fcc.ui_pop_style_var(4)
        fcc.ui_pop_style_color(3)
        return
    end

    fcc.ui_set_window_pos(0, sh - bh)
    fcc.ui_set_window_size(sw, bh)
    winX, winY = fcc.ui_get_window_pos()
    winW, winH = fcc.ui_get_window_size()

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

    -- Deferred copy-to (file dialog after ui_end)
    if M.pendingCopyFile then
        local cpath = M.pendingCopyFile
        M.pendingCopyFile = nil
        local fn = cpath:match("[^/\\]+$") or cpath
        local savePath = fcc.file_save_dialog(fn, fn)
        if savePath and savePath ~= "" then
            if fcc.copy_file(cpath, savePath) then
                fcc.show_toast(tr("已复制到") .. ": " .. savePath)
            else
                fcc.show_toast(tr("复制失败"))
            end
        end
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

-- "Set as Cover" — placed after "视频截帧" in the context menu.
-- Visible only when current file is a video and filmstrip is open.
fcc.register_menu_item("设为封面", function()
    local src = fcc.viewer_get_current_source and fcc.viewer_get_current_source() or ""
    if src == "" then return end
    if not isVideoPath(src) then return end
    M.pendingSetCover = src
end, "视频截帧", function()
    -- visible callback: only show for video files AND when filmstrip is open
    local src = fcc.viewer_get_current_source and fcc.viewer_get_current_source() or ""
    return src ~= "" and isVideoPath(src) and M.visible
end)

fcc.on_render(function() renderUI() end)

-- ── Debug interface ─────────────────────────────────────────────────────────
M._debug = function()
    local nt, nr = 0, 0
    for _, t in pairs(M.thumbs) do
        nt = nt + 1
        if t.state == "ready" then nr = nr + 1 end
    end
    -- 当前视频缩略图实际请求路径（验证设为封面后使用封面图）
    local src = fcc.viewer_get_current_source and fcc.viewer_get_current_source() or ""
    local cur = M.thumbs[src]
    local curInfo = "none"
    if cur then
        curInfo = tostring(cur.reqPath or "") .. "|" .. tostring(cur.state)
    end
    return string.format(
        "visible=%s fileCount=%d curIdx=%d scroll=%.0f/%.0f cOff=%.0f/%.0f thumbs=%d/%d thumbSize=%d hovered=%d edgeSpeed=%.0f req=%s",
        tostring(M.visible), fcc.get_file_count(), fcc.get_current_file_index(),
        M.scrollOffset, M.scrollTarget, M_contentOffset, M_contentOffsetTarget,
        nr, nt, THUMB(), M.hoveredIdx, M.edgeScrollSpeed, curInfo)
end
filmstrip_debug = M._debug

log("Filmstrip v9 loaded. Enter=toggle Esc=close Wheel=scroll Ctrl+Wheel/↑↓=zoom Click=navigate Right-click=menu")
