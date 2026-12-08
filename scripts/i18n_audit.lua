-- ============================================================================
-- i18n_audit.lua — 多语言键完整性审计（fcc 插件子命令入口，免编译）
--
-- 用法: fcc lua scripts/i18n_audit.lua        (仓库根目录下运行)
--       失败(官方语言缺键)时脚本 error → fcc lua 返回退出码 1，可接 CI/CTest。
-- 语义同 scripts/i18n_audit.py：基准=en_US；zh_CN 为源语言(缺失回退中文原文)，
-- 只报告不计失败。
-- ============================================================================

local OFFICIAL = { "en_US", "zh_CN", "ja_JP", "fr_FR", "de_DE", "es_ES" }
local SOURCE = { zh_CN = true }

local function readf(path)
    if fcc and fcc.read_file then
        local s = fcc.read_file(path)
        if s then return s end
    end
    local f = io.open(path, "rb")
    if not f then return nil end
    local s = f:read("*a")
    f:close()
    return s
end

-- 极简 JSON 解析（对象/字符串/数字/布尔/null；\uXXXX 转 UTF-8）
local function parse_json(src)
    local i = 1
    local function skip_ws()
        while i <= #src and src:sub(i, i):match("[ \t\r\n]") do i = i + 1 end
    end
    local utf8_byte -- forward decl
    local function value()
        skip_ws()
        local c = src:sub(i, i)
        if c == "{" then
            local obj = {}
            i = i + 1
            skip_ws()
            if src:sub(i, i) == "}" then i = i + 1 return obj end
            while true do
                skip_ws()
                local k = value()
                skip_ws()
                assert(src:sub(i, i) == ":", "json: 期望 ':' at " .. i)
                i = i + 1
                obj[k] = value()
                skip_ws()
                local d = src:sub(i, i)
                if d == "," then i = i + 1
                elseif d == "}" then i = i + 1 return obj
                else error("json: 期望 ',' 或 '}' at " .. i) end
            end
        elseif c == "[" then
            local arr = {}
            i = i + 1
            skip_ws()
            if src:sub(i, i) == "]" then i = i + 1 return arr end
            while true do
                arr[#arr + 1] = value()
                skip_ws()
                local d = src:sub(i, i)
                if d == "," then i = i + 1
                elseif d == "]" then i = i + 1 return arr
                else error("json: 期望 ',' 或 ']' at " .. i) end
            end
        elseif c == '"' then
            local out = {}
            i = i + 1
            while true do
                local ch = src:sub(i, i)
                if ch == "" then error("json: 字符串未闭合") end
                if ch == '"' then i = i + 1 break end
                if ch ~= "\\" then
                    out[#out + 1] = ch
                    i = i + 1
                else
                    local e = src:sub(i + 1, i + 1)
                    i = i + 2
                    if e == "n" then out[#out + 1] = "\n"
                    elseif e == "t" then out[#out + 1] = "\t"
                    elseif e == "r" then out[#out + 1] = "\r"
                    elseif e == "b" then out[#out + 1] = "\b"
                    elseif e == "f" then out[#out + 1] = "\f"
                    elseif e == "/" then out[#out + 1] = "/"
                    elseif e == '"' then out[#out + 1] = '"'
                    elseif e == "\\" then out[#out + 1] = "\\"
                    elseif e == "u" then
                        local cp = tonumber(src:sub(i, i + 4), 16)
                        i = i + 5
                        out[#out + 1] = utf8_byte(cp)
                    else error("json: 未知转义 \\" .. e) end
                end
            end
            return table.concat(out)
        elseif c == "t" then i = i + 4 return true
        elseif c == "f" then i = i + 5 return false
        elseif c == "n" then i = i + 4 return nil
        else
            local j = i
            while j <= #src and src:sub(j, j):match("[-+0-9.eE]") do j = j + 1 end
            local n = tonumber(src:sub(i, j - 1))
            i = j
            return n
        end
    end

    utf8_byte = function(cp)
        if cp < 0x80 then return string.char(cp) end
        if cp < 0x800 then
            return string.char(0xC0 + math.floor(cp / 64), 0x80 + (cp % 64))
        end
        if cp < 0x10000 then
            return string.char(0xE0 + math.floor(cp / 4096),
                               0x80 + (math.floor(cp / 64) % 64), 0x80 + (cp % 64))
        end
        return string.char(0xF0 + math.floor(cp / 262144),
                           0x80 + (math.floor(cp / 4096) % 64),
                           0x80 + (math.floor(cp / 64) % 64), 0x80 + (cp % 64))
    end

    local v = value()
    return v
end

local function load_lang(path)
    local raw = readf(path)
    if not raw then return nil end
    local ok, data = pcall(parse_json, raw)
    if not ok then return nil, data end
    local tr = data.translations
    if type(tr) ~= "table" then return nil, "缺少 translations 对象" end
    return tr
end

local REF = "en_US"
local ref_tr, err = load_lang("res/i18n/" .. REF .. ".json")
if not ref_tr then error("i18n_audit: 基准语言读取失败 res/i18n/" .. REF .. ".json (" .. tostring(err) .. ")") end
local ref_keys = {}
for k in pairs(ref_tr) do ref_keys[k] = true end

local ref_count = 0
for _ in pairs(ref_keys) do ref_count = ref_count + 1 end
print("i18n audit — 基准 " .. REF .. " = " .. ref_count .. " 键")

local failures = {}
for _, code in ipairs(OFFICIAL) do
    local tr, e = load_lang("res/i18n/" .. code .. ".json")
    if not tr then
        failures[#failures + 1] = code .. ": 读取失败 " .. tostring(e)
        print(string.format("  %-6s keys=0 [FAIL]", code))
        goto continue
    end
    local n, empty, extra = 0, {}, {}
    for k, v in pairs(tr) do
        n = n + 1
        if not ref_keys[k] then extra[#extra + 1] = k end
        if type(v) ~= "string" or v == "" then empty[#empty + 1] = k end
    end
    local miss = {}
    for k in pairs(ref_keys) do
        if tr[k] == nil then miss[#miss + 1] = k end
    end
    table.sort(miss)
    table.sort(extra)
    table.sort(empty)
    if SOURCE[code] then
        print(string.format("  %-6s 源语言 keys=%5d missing=%3d extra=%3d empty=%3d [info]",
                            code, n, #miss, #extra, #empty))
    else
        print(string.format("  %-6s 官方 keys=%5d missing=%3d extra=%3d empty=%3d [%s]", code, n, #miss,
                            #extra, #empty, (#miss == 0 and #extra == 0 and #empty == 0) and "OK" or "DRIFT"))
        if #miss > 0 then
            failures[#failures + 1] = code .. ": 缺失 " .. #miss .. " 键"
            for j = 1, math.min(#miss, 20) do print("      - " .. miss[j]) end
            if #miss > 20 then print("      ... 共 " .. #miss .. " 键") end
        end
        if #empty > 0 then
            failures[#failures + 1] = code .. ": 空译文 " .. #empty .. " 键"
            for j = 1, math.min(#empty, 20) do print("      - " .. empty[j]) end
        end
    end
    ::continue::
end

if #failures > 0 then
    print("FAIL: " .. table.concat(failures, "; "))
    error("i18n audit failed: " .. table.concat(failures, "; "))
end
print("PASS: 各官方语言键完整")
