-- ===========================================================================
-- explorer.lua v9 — Picasa-style Bottom Filmstrip for fcc
--
-- Key design:
--   • Background: COL_WindowBg alpha=0.5 (50% transparent, see-through to image)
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

-- ── Palette (50% transparent → alpha=0.5, see through to image below) ───────
local C = {
    barBg    = {0.071, 0.071, 0.082, 0.5},
    tDim     = {0.430, 0.430, 0.470, 1.0},
}

-- ── Layout ──────────────────────────────────────────────────────────────────
-- Display sizes (zoom). Always decode at max display size so GPU never upscales.
local ThumbSizes = {48, 64, 80, 96, 112, 128, 160, 192, 224, 256}
local thumbIdx   = 4
local THUMB_REQ  = ThumbSizes[#ThumbSizes]  -- 256
local THUMB_GAP  = 4
local BAR_PAD    = 8
local function THUMB()  return ThumbSizes[thumbIdx] end
local function CELL_W() return THUMB() + THUMB_GAP end
local function BAR_H()  return math.floor(THUMB() * 1.35) + BAR_PAD * 2 end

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

-- Thumbnail cache
M.thumbs     = {}
M.thumbOrder = {}

-- Window geometry
local winX, winY = 0, 0
local winW, winH = 0, 0
local lastFileIdx  = -1
local m_wasVisible = false
local lastScreenWidth = 0  -- track screen resize to trigger recenter

-- ── Utilities ───────────────────────────────────────────────────────────────
local function log(msg) fcc.log("[filmstrip] " .. tostring(msg)) end
local function tr(key)  return fcc.tr(key) end

-- ── Thumbnail lifecycle ─────────────────────────────────────────────────────
local function requestThumb(path)
    local t = M.thumbs[path]
    if t then
        if t.state == "ready" and t.texId > 0 then return end
        if t.state == "requested" then return end
        t.state = "requested"
        t.reqTime = fcc.ui_get_time()
        fcc.request_thumbnail(path, THUMB_REQ)
        return
    end
    M.thumbs[path] = { texId=0, w=0, h=0, origW=0, origH=0, duration=-1,
                       fname="", state="requested", reqTime=fcc.ui_get_time() }
    M.thumbOrder[#M.thumbOrder + 1] = path
    -- Cache filename at request time (avoids repeated string matching on hover)
    M.thumbs[path].fname = path:match("[^/\\]+$") or path
    fcc.request_thumbnail(path, THUMB_REQ)
end

local MAX_POLL = 24
local function pollThumbs()
    local polled = 0
    local now = fcc.ui_get_time()
    for i = 1, #M.thumbOrder do
        if polled >= MAX_POLL then break end
        local path = M.thumbOrder[i]
        local t = M.thumbs[path]
        if t and t.state == "requested" then
            local texId, w, h, origW, origH, durationSec = fcc.poll_thumbnail(path)
            if texId and texId > 0 then
                t.texId = texId
                t.w = w
                t.h = h
                t.origW = origW or 0
                t.origH = origH or 0
                t.duration = durationSec or -1
                t.state = "ready"
                polled = polled + 1
            elseif now - (t.reqTime or 0) > 10.0 then
                t.state = "failed"
            end
        end
    end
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
local M_contentOffset       = 0  -- current animated centering offset
local M_contentOffsetTarget = 0  -- target centering offset (lerped toward)

local function centerOn(idx, fileCount)
    local cw = CELL_W()
    local contentW = winW - 2 * BAR_PAD
    local totalW = fileCount * cw
    -- If all thumbnails fit in the viewport, center them instead of left-aligning
    if totalW <= contentW then
        M_contentOffsetTarget = (contentW - totalW) * 0.5
        M.scrollTarget = 0
    else
        M_contentOffsetTarget = 0
        M.scrollTarget = idx * cw + cw * 0.5 - contentW * 0.5
        local maxOff = totalW - contentW
        M.scrollTarget = math.max(0, math.min(maxOff, M.scrollTarget))
    end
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
    local cw      = CELL_W()
    local thumbSz = THUMB()
    local now     = fcc.ui_get_time()
    local dt      = M.lastTime > 0 and math.min(0.05, now - M.lastTime) or 0.016
    M.lastTime = now

    -- 1. Recenter when current file changes externally
    if curIdx ~= lastFileIdx then
        lastFileIdx = curIdx
        centerOn(curIdx, fileCount)
    end

    -- 1b. Snap to target on first frame after open (prevents jump from stale position)
    if M.snapNext then
        M.snapNext = false
        M.scrollOffset = M.scrollTarget
        M_contentOffset = M_contentOffsetTarget
    end

    -- 1c. Wheel → scroll strip; Ctrl+Wheel → zoom only (no scroll / no edge-scroll).
    local ctrlHeld = fcc.ui_key_ctrl and fcc.ui_key_ctrl() or false
    if fcc.ui_is_window_hovered() then
        local wheel = fcc.ui_get_mouse_wheel and fcc.ui_get_mouse_wheel() or 0
        if wheel ~= 0 then
            if ctrlHeld then
                M.pendingZoom = M.pendingZoom + ((wheel > 0) and 1 or -1)
            else
                local contentW = winW - 2 * BAR_PAD
                local maxOff = math.max(0, fileCount * cw - contentW)
                M.scrollTarget = math.max(0, math.min(maxOff, M.scrollTarget - wheel * cw * 3))
            end
        end
    end

    -- 2. Progressive edge scroll (off while Ctrl held — must not mix with zoom)
    if M.edgeScrollSpeed ~= 0 and not ctrlHeld then
        local contentW = winW - 2 * BAR_PAD
        M.scrollTarget = M.scrollTarget + M.edgeScrollSpeed * dt
        local maxOff = math.max(0, fileCount * cw - contentW)
        M.scrollTarget = math.max(0, math.min(maxOff, M.scrollTarget))
    end

    -- 3. Frame-rate-independent smooth scroll.
    --    Only scrollOffset is animated; M_contentOffset is always snapped
    --    to its target (it changes infrequently — only on short/long list
    --    transitions). This avoids dual-animation conflicts that cause bounce.
    M.scrollOffset = smoothApproach(M.scrollOffset, M.scrollTarget, dt)
    M_contentOffset = M_contentOffsetTarget

    -- 4. Hover scale animation (frame-rate independent)
    local targetScale = (M.hoveredIdx >= 0) and 1.0 or 0.0
    local hoverRate = 14.88  -- ~0.22 per frame at 60fps → exp(-14.88/60) ≈ 0.78
    M.hoverScale = targetScale + (M.hoverScale - targetScale) * math.exp(-hoverRate * dt)
    if math.abs(targetScale - M.hoverScale) < 0.01 then M.hoverScale = targetScale end

    -- 5. Background is provided by ImGui COL_WindowBg (alpha=0.5, 50% transparent)
    --    Do NOT draw a second rect — double alpha-compositing would increase opacity.

    -- 6. Content origin — use fixed BAR_PAD instead of ImGui cursor pos.
    --    ImGui cursor position can fluctuate frame-to-frame due to layout
    --    interactions (InvisibleButton sizes, popup state, etc.), which
    --    causes visual jitter/bounce in thumbnail positions.
    local orgX = BAR_PAD
    local orgY = BAR_PAD

    -- 7. Vertical layout
    local contentH   = winH - 2 * BAR_PAD
    local baseBottom = orgY + contentH - math.floor(thumbSz * 0.15)

    -- 8. Visible range
    local firstVisible = math.max(0, math.floor(M.scrollOffset / cw) - 1)
    local lastVisible  = math.min(fileCount - 1,
        math.ceil((M.scrollOffset + winW) / cw) + 1)

    -- 9. Request / poll (keep all thumbs — small enough, no eviction)
    for i = math.max(0, firstVisible - 3), math.min(fileCount - 1, lastVisible + 3) do
        local path = fcc.get_file_path(i)
        if path and path ~= "" then
            requestThumb(path)
        end
    end
    pollThumbs()

    -- 10. Render thumbnails (no borders — clean Picasa style)
    M.hoveredIdx = -1

    for i = firstVisible, lastVisible do
        local path = fcc.get_file_path(i)
        if not path or path == "" then goto next_thumb end

        -- Cell center X in window-local coords (apply centering offset when content < viewport)
        local centerX = i * cw + cw * 0.5 - M.scrollOffset + orgX + M_contentOffset
        if centerX < -cw or centerX > winW + cw then goto next_thumb end

        local isHov = (i == M.lastHoverIdx)

        local scale = isHov and (1.0 + 0.20 * M.hoverScale) or 1.0
        local dw = math.floor(thumbSz * scale)
        local dh = math.floor(thumbSz * scale)

        local dx = math.floor(centerX - dw * 0.5)
        local dy = math.floor(baseBottom - dh)

        -- Invisible button for hit-testing
        fcc.ui_set_cursor_pos(dx, dy)
        local clicked   = fcc.ui_invisible_button("##thumb_" .. i, dw, dh)
        local hovered   = fcc.ui_is_item_hovered()
        local dClicked  = fcc.ui_is_item_double_clicked()

        if hovered then
            M.hoveredIdx   = i
            M.lastHoverIdx = i
        end

        -- Right-click context menu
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

        -- No card background — thumbnails float on transparent bar (Picasa style)

        -- Thumbnail image or placeholder
        local t = M.thumbs[path]
        if t and t.state == "ready" and t.texId > 0 then
            local maxDim = math.max(t.w, t.h)
            if maxDim > 0 then
                local fitScale = thumbSz / maxDim * scale
                local iw = math.floor(t.w * fitScale + 0.5)
                local ih = math.floor(t.h * fitScale + 0.5)
                fcc.ui_set_cursor_pos(
                    math.floor(centerX - iw * 0.5),
                    math.floor(baseBottom - ih))
                fcc.ui_image(t.texId, iw, ih)
            end
        else
            local lbl = (t and t.state == "failed") and "X" or ". . ."
            local tw, th = fcc.ui_calc_text_size(lbl)
            fcc.ui_set_cursor_pos(
                math.floor(centerX - tw * 0.5),
                math.floor(dy + dh * 0.5 - th * 0.5))
            fcc.ui_text_colored(C.tDim[1], C.tDim[2], C.tDim[3], C.tDim[4], lbl)
        end

        -- Click → defer navigation to post-End
        if clicked or dClicked then
            M.pendingNav = { idx = i, fileCount = fileCount }
        end

        ::next_thumb::
    end

    -- 11. Progressive edge scroll using mouse position (only when content overflows)
    --     Computed before the hover label so edge-scroll can swap label to id/total.
    M.edgeScrollSpeed = 0
    if fcc.ui_is_window_hovered() then
        local contentW = winW - 2 * BAR_PAD
        local totalW = fileCount * cw
        if totalW > contentW then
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
    end

    -- 10b. Hover label below thumbnail
    --     Normal: filename + resolution/duration.
    --     While scrolling, hovering the single leftmost or rightmost visible
    --     thumbnail shows id/total instead of file info.
    if M.hoveredIdx >= 0 then
        local hoverPath = fcc.get_file_path(M.hoveredIdx)
        if hoverPath and hoverPath ~= "" then
            local hcw = CELL_W()
            local hCenterX = M.hoveredIdx * hcw + hcw * 0.5 - M.scrollOffset + orgX + M_contentOffset

            -- Find the leftmost / rightmost thumbnails currently intersecting the viewport
            local leftMost, rightMost = nil, nil
            local half = thumbSz * 0.5
            for i = firstVisible, lastVisible do
                local cx = i * cw + cw * 0.5 - M.scrollOffset + orgX + M_contentOffset
                if cx + half > 0 and cx - half < winW then
                    if not leftMost then leftMost = i end
                    rightMost = i
                end
            end
            local atEdgeThumb = (M.hoveredIdx == leftMost) or (M.hoveredIdx == rightMost)
            -- Scrolling: edge-driven speed active, or smooth scroll still catching up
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
            -- Position: centered below the thumbnail
            local labelY = math.floor(baseBottom + 2)
            -- Clamp X so as much text as possible stays on-screen (no ellipsis truncation)
            local labelX = math.floor(hCenterX - tw * 0.5)
            local minX = BAR_PAD
            local maxX = winW - BAR_PAD - tw
            if maxX < minX then
                labelX = minX  -- text wider than bar: left-align, allow overflow right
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
        end
    end

    if M.requestClose then
        M.requestClose = false
        if M.visible then
            M.visible = false
            fcc.set_fullscreen_ui(false)
            m_wasVisible = false
        end
    end

    if M.pendingZoom ~= 0 then
        local oldCw = CELL_W()
        local oldSz = THUMB()
        thumbIdx = math.max(1, math.min(#ThumbSizes, thumbIdx + M.pendingZoom))
        M.pendingZoom = 0
        if oldSz ~= THUMB() and oldCw > 0 then
            -- Keep the same content under the viewport center (no jump / "scroll")
            local newCw = CELL_W()
            local contentW = winW - 2 * BAR_PAD
            local center = M.scrollTarget + contentW * 0.5
            local centerIdx = center / oldCw
            local maxOff = math.max(0, fcc.get_file_count() * newCw - contentW)
            M.scrollTarget = math.max(0, math.min(maxOff, centerIdx * newCw - contentW * 0.5))
            M.scrollOffset = M.scrollTarget
        end
    end

    if not M.visible then
        if m_wasVisible then
            m_wasVisible = false
            fcc.set_fullscreen_ui(false)
        end
        return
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

    -- Push styles: 4 vars + 3 colors
    fcc.ui_push_style_color(COL_WindowBg, C.barBg[1], C.barBg[2], C.barBg[3], C.barBg[4])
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

fcc.on_render(function() renderUI() end)

-- ── Debug interface ─────────────────────────────────────────────────────────
M._debug = function()
    local nt, nr = 0, 0
    for _, t in pairs(M.thumbs) do
        nt = nt + 1
        if t.state == "ready" then nr = nr + 1 end
    end
    return string.format(
        "visible=%s fileCount=%d curIdx=%d scroll=%.0f/%.0f cOff=%.0f/%.0f thumbs=%d/%d thumbSize=%d hovered=%d edgeSpeed=%.0f",
        tostring(M.visible), fcc.get_file_count(), fcc.get_current_file_index(),
        M.scrollOffset, M.scrollTarget, M_contentOffset, M_contentOffsetTarget,
        nr, nt, THUMB(), M.hoveredIdx, M.edgeScrollSpeed)
end
filmstrip_debug = M._debug

log("Filmstrip v9 loaded. Enter=toggle Esc=close Wheel=scroll Ctrl+Wheel/↑↓=zoom Click=navigate Right-click=menu")
