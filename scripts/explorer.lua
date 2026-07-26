-- explorer.lua — Pure Lua Image Browser for fcc
-- Toggle with Enter key (configurable in Settings → Keybinds)
-- Features: directory browsing, file list, open images, file info

local M = {}

-- ===== State =====
M.visible = false
M.currentDir = ""
M.entries = {}        -- {name=, size=, isDir=, path=}
M.selectedIdx = 0     -- 1-based, 0=none
M.history = {}        -- directory stack for "back"
M.statusMsg = ""

-- Image extensions for filtering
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

-- ===== Navigation =====
local function navigateTo(dir)
    M.currentDir = dir
    M.selectedIdx = 0
    M.statusMsg = ""

    -- Build image filter pattern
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

    -- Load subdirectories (from full listing)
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
        -- Open image: use viewer_navigate approach
        -- We set the current file path via navigate_file isn't specific enough
        -- Best approach: close explorer and show toast, user can find it
        M.statusMsg = "Selected: " .. e.name
        fcc.show_toast("Explorer: " .. e.name)
        -- For now just select it (can't directly load arbitrary file)
        M.selectedIdx = idx
    end
end

-- ===== UI Render (called from on_update, throttled ~10fps) =====
local function renderUI()
    if not M.visible then return end

    local sw, sh = fcc.viewer_get_screen_size()
    local winW = sw * 0.7
    local winH = sh * 0.75
    local winX = (sw - winW) * 0.5
    local winY = (sh - winH) * 0.5

    -- flags: NoCollapse(2) + NoMove(4) = 6
    local open = fcc.ui_begin("Image Browser##explorer", winX, winY, winW, winH, 6)
    if not open then M.visible = false; fcc.ui_end(); return end

    -- Toolbar
    if fcc.ui_button("Up##exp_up") then goBack() end
    fcc.ui_same_line()
    if fcc.ui_button("Close##exp_close") then M.visible = false end
    fcc.ui_same_line()
    fcc.ui_text("Path: " .. M.currentDir)
    fcc.ui_separator()

    -- File list
    for i, e in ipairs(M.entries) do
        local icon = e.isDir and "[D]" or (isImage(e.name) and "[I]" or "[ ]")
        local sizeStr = (not e.isDir and e.size > 0) and ("  " .. formatSize(e.size)) or ""
        local label = string.format("%s %s%s", icon, e.name, sizeStr)

        local isSel = (i == M.selectedIdx)
        if fcc.ui_button(label .. "##exp_" .. i) then
            M.selectedIdx = i
            openEntry(i)
        end
    end

    -- Status bar
    fcc.ui_separator()
    fcc.ui_text(M.statusMsg)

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
end

-- ===== Register keybind: Enter (257) =====
fcc.register_keybind(
    "toggle_explorer", "图片浏览器", "插件",
    257, 0, "Enter",
    onToggle
)

-- ===== Update callback =====
fcc.on_update(function() renderUI() end)

fcc.log("[explorer] Image browser loaded (Enter to toggle)")
