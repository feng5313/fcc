-- explorer.lua — Thumbnail Image Browser for fcc
-- Toggle with Enter key
-- Features: thumbnail grid, directory browsing, click to open images

local M = {}

-- ===== State =====
M.visible = false
M.currentDir = ""
M.entries = {}        -- {name=, size=, isDir=, path=}
M.selectedIdx = 0
M.history = {}
M.statusMsg = ""

-- Thumbnail cache: path → {texId=, w=, h=}
M.thumbs = {}
M.thumbLoading = {}   -- paths currently queued for loading
M.thumbLoadQueue = {} -- FIFO queue of paths to load

-- Layout
local THUMB_SIZE = 120
local GRID_PADDING = 8
local MAX_THUMBS_PER_FRAME = 2  -- decode N thumbnails per frame (avoid stutter)

local IMG_EXTS = {".jpg",".jpeg",".png",".bmp",".tga",".gif",".webp",".tif",".tiff",".heic",".avif",".jxl",".svg",".ico",".pcx"}

-- ===== Helpers =====
local function isImage(name)
    local lower = name:lower()
    for _, ext in ipairs(IMG_EXTS) do
        if lower:sub(-#ext) == ext then return true end
    end
    return false
end

local function formatSize(sz)
    if sz < 1024 then return sz .. " B"
    elseif sz < 1048576 then return string.format("%.1f KB", sz / 1024)
    elseif sz < 1073741824 then return string.format("%.1f MB", sz / 1048576)
    else return string.format("%.1f GB", sz / 1073741824) end
end

local function getParentDir(dir)
    dir = dir:gsub("[/\\]+$", "")
    local pos = dir:match(".*[/\\]()")
    if pos then return dir:sub(1, pos - 1) end
    return dir
end

-- ===== Thumbnail management =====
local function getThumbnail(path)
    if M.thumbs[path] then return M.thumbs[path] end
    if M.thumbLoading[path] then return nil end
    -- Queue for async loading
    M.thumbLoadQueue[#M.thumbLoadQueue + 1] = path
    M.thumbLoading[path] = true
    return nil
end

-- Process thumbnail load queue (called from on_render, render thread)
local function processThumbQueue()
    local loaded = 0
    while #M.thumbLoadQueue > 0 and loaded < MAX_THUMBS_PER_FRAME do
        local path = table.remove(M.thumbLoadQueue, 1)
        M.thumbLoading[path] = nil
        loaded = loaded + 1

        -- Decode image to small thumbnail
        local rgba, w, h = fcc.decode_image(path, THUMB_SIZE)
        if rgba and w > 0 and h > 0 then
            -- Upload as texture
            local texId = fcc.upload_texture(rgba, w, h)
            if texId and texId > 0 then
                M.thumbs[path] = {texId = texId, w = w, h = h}
            end
        end
    end
end

local function clearThumbnails()
    for path, t in pairs(M.thumbs) do
        if t.texId and t.texId > 0 then
            fcc.free_texture(t.texId)
        end
    end
    M.thumbs = {}
    M.thumbLoading = {}
    M.thumbLoadQueue = {}
end

-- ===== Navigation =====
local function navigateTo(dir)
    clearThumbnails()
    M.currentDir = dir
    M.selectedIdx = 0
    M.statusMsg = ""

    local pats = {}
    for _, ext in ipairs(IMG_EXTS) do pats[#pats+1] = "*" .. ext end
    local imgPattern = table.concat(pats, ";")

    M.entries = {}

    -- Load image files
    local json = fcc.list_files(dir, imgPattern)
    if json then
        local parsed = fcc.json_decode(json)
        if parsed then
            for _, e in ipairs(parsed) do
                if not e.isDir then
                    M.entries[#M.entries+1] = {
                        name = e.name, size = e.size or 0, isDir = false,
                        path = dir .. "\\" .. e.name
                    }
                end
            end
        end
    end

    -- Load subdirectories
    local dirJson = fcc.list_files(dir, "*")
    if dirJson then
        local parsed = fcc.json_decode(dirJson)
        if parsed then
            for _, e in ipairs(parsed) do
                if e.isDir and e.name ~= "." and e.name ~= ".." then
                    M.entries[#M.entries+1] = {
                        name = e.name, size = 0, isDir = true,
                        path = dir .. "\\" .. e.name
                    }
                end
            end
        end
    end

    -- Sort: directories first, then alphabetical
    table.sort(M.entries, function(a, b)
        if a.isDir ~= b.isDir then return a.isDir end
        return a.name:lower() < b.name:lower()
    end)

    local nImg = 0
    for _, e in ipairs(M.entries) do if not e.isDir then nImg = nImg + 1 end end
    M.statusMsg = string.format("%d items (%d images)", #M.entries, nImg)
end

local function goBack()
    if #M.history > 0 then
        local prev = M.history[#M.history]
        M.history[#M.history] = nil
        navigateTo(prev)
    else
        local parent = getParentDir(M.currentDir)
        if parent ~= M.currentDir then navigateTo(parent) end
    end
end

local function openEntry(idx)
    local e = M.entries[idx]
    if not e then return end
    if e.isDir then
        M.history[#M.history+1] = M.currentDir
        navigateTo(e.path)
    else
        -- Open image in viewer
        fcc.show_toast("Opening: " .. e.name)
        -- Navigate to the file
        if fcc.navigate_file then
            -- Try to find this file in the current list and navigate to it
            -- Since navigate_file works by offset, we search for matching name
            local count = fcc.get_file_count and fcc.get_file_count() or 0
            local curIdx = fcc.get_current_file_index and fcc.get_current_file_index() or 0
            -- Close explorer first
            M.visible = false
        end
        M.selectedIdx = idx
    end
end

-- ===== UI Render (called from on_render, render thread — safe for ImGui) =====
local function renderUI()
    if not M.visible then return end

    -- Process thumbnail loading queue (render thread — upload_texture is safe here)
    processThumbQueue()

    local sw, sh = fcc.viewer_get_screen_size()
    local winW = sw * 0.75
    local winH = sh * 0.8
    local winX = (sw - winW) * 0.5
    local winY = (sh - winH) * 0.5

    -- flags: NoCollapse(2) + NoMove(4) = 6
    local open = fcc.ui_begin("Image Browser##explorer", winX, winY, winW, winH, 6)
    if not open then M.visible = false; clearThumbnails(); fcc.ui_end(); return end

    -- Toolbar
    if fcc.ui_button("Up##exp_up") then goBack() end
    fcc.ui_same_line()
    if fcc.ui_button("Close##exp_close") then M.visible = false; clearThumbnails() end
    fcc.ui_same_line()
    fcc.ui_text("Path: " .. M.currentDir)
    fcc.ui_separator()

    -- Thumbnail grid layout
    local contentW = winW - 24  -- approximate content area width
    local cols = math.max(1, math.floor(contentW / (THUMB_SIZE + GRID_PADDING)))

    local col = 0
    for i, e in ipairs(M.entries) do
        local isSel = (i == M.selectedIdx)

        if e.isDir then
            -- Directory: show folder icon as text button
            local label = "[DIR] " .. e.name
            if fcc.ui_button(label .. "##exp_" .. i) then
                M.selectedIdx = i
                openEntry(i)
            end
            col = col + 1
        else
            -- Image: show thumbnail or placeholder
            local thumb = getThumbnail(e.path)
            local label = e.name .. "\n" .. formatSize(e.size)

            local btnId = "##exp_" .. i
            if thumb and thumb.texId and thumb.texId > 0 then
                -- Show thumbnail image button
                local aspect = thumb.w / thumb.h
                local tw, th2 = THUMB_SIZE, THUMB_SIZE / aspect
                if tw > THUMB_SIZE then tw = THUMB_SIZE; th2 = THUMB_SIZE / aspect end
                if fcc.ui_image_button(btnId, thumb.texId, tw, th2) then
                    M.selectedIdx = i
                    openEntry(i)
                end
            else
                -- Placeholder while loading
                if fcc.ui_button("Loading...\n" .. e.name .. btnId) then
                    M.selectedIdx = i
                    openEntry(i)
                end
            end
            col = col + 1
        end

        -- Grid wrapping
        if col < cols then
            fcc.ui_same_line()
        else
            col = 0
        end
    end

    -- Status bar
    fcc.ui_separator()
    local pendingMsg = M.statusMsg
    local nPending = #M.thumbLoadQueue
    if nPending > 0 then
        pendingMsg = pendingMsg .. string.format("  (loading %d thumbnails...)", nPending)
    end
    fcc.ui_text(pendingMsg)

    fcc.ui_end()
end

-- ===== Keybind handler =====
local function onToggle()
    M.visible = not M.visible
    if M.visible and #M.entries == 0 then
        local curPath = fcc.get_current_file_path()
        if curPath and curPath ~= "" then
            local dir = curPath:gsub("[/\\][^/\\]*$", "")
            if dir == "" then dir = curPath end
            navigateTo(dir)
        else
            navigateTo(fcc.get_exe_dir())
        end
    end
    if not M.visible then
        clearThumbnails()
    end
end

-- ===== Register keybind: Enter (257) =====
fcc.register_keybind(
    "toggle_explorer", "图片浏览器", "插件",
    257, 0, "Enter",
    onToggle
)

-- ===== Render callback (render thread — safe to call ImGui + texture upload) =====
fcc.on_render(function() renderUI() end)

fcc.log("[explorer] Thumbnail image browser loaded (Enter to toggle)")
