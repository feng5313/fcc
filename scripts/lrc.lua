-- ============================================================================
-- lrc.lua — fcc 自动歌词下载脚本 (LuaJIT)
-- 中文优先从网易云音乐和QQ音乐下载歌词
-- API 参考: foo_openlyrics (github.com/jacquesh/foo_openlyrics)
--
-- 功能:
--   1. 音乐文件加载时自动触发搜索
--   2. 优先从网易云音乐搜索+下载歌词
--   3. 其次从QQ音乐搜索+下载歌词
--   4. 将歌词保存为同名 .lrc 文件
--   5. 提供 fcc.download_lyrics(path) 手动触发函数
-- ============================================================================

local fcc = fcc  -- 全局 fcc 模块

-- ---------------------------------------------------------------------------
-- 工具函数
-- ---------------------------------------------------------------------------

-- 从文件路径提取文件名（不含扩展名）
local function get_basename(path)
    -- 处理 / 和 \
    local name = path
    local pos = name:match("^.+[/\\](.+)$")
    if pos then name = pos end
    -- 去掉扩展名
    name = name:gsub("%.[^.]+$", "")
    return name
end

-- 从文件路径提取目录（带尾部斜杠）
local function get_dir(path)
    local dir = path:match("^(.+[/\\]).+$")
    return dir or ""
end

-- 从文件路径获取 LRC 文件路径
local function get_lrc_path(music_path)
    return music_path:gsub("%.[^.]+$", "") .. ".lrc"
end

-- 尝试从文件名提取歌手和标题
-- 返回候选列表: {{artist=, title=, source=}, ...} 按优先级排序
local function parse_artist_title(filepath)
    local candidates = {}

    -- 策略1: 优先从 tag 读取歌名和歌手（最准确）
    if fcc.read_music_tags then
        local tag_title, tag_artist = fcc.read_music_tags(filepath)
        if tag_title and tag_title ~= "" then
            candidates[#candidates + 1] = {
                artist = tag_artist or "",
                title = tag_title,
                source = "tag"
            }
        end
    end

    -- 策略2-4: 从文件名解析
    local name = get_basename(filepath)

    -- 策略2: "Artist - Title" 格式
    local a, t = name:match("^(.+)%s*-%s*(.+)$")
    if a and t then
        local artist_clean = a:match("^%s*(.-)%s*$")
        local title_clean = t:match("^%s*(.-)%s*$")
        -- 避免与 tag 结果重复
        local dup = false
        for _, c in ipairs(candidates) do
            if c.title == title_clean and c.artist == artist_clean then dup = true break end
        end
        if not dup then
            candidates[#candidates + 1] = {
                artist = artist_clean,
                title = title_clean,
                source = "filename"
            }
        end
        -- 策略3: 交换位置 "Title - Artist" 也可尝试
        local dup2 = false
        for _, c in ipairs(candidates) do
            if c.title == artist_clean and c.artist == title_clean then dup2 = true break end
        end
        if not dup2 then
            candidates[#candidates + 1] = {
                artist = title_clean,
                title = artist_clean,
                source = "filename_swapped"
            }
        end
    else
        -- 策略4: 无法分割，用整个文件名作为标题
        local dup = false
        for _, c in ipairs(candidates) do
            if c.title == name then dup = true break end
        end
        if not dup then
            candidates[#candidates + 1] = {
                artist = "",
                title = name,
                source = "filename_only"
            }
        end
    end

    return candidates
end

-- 检查字符串是否包含 CJK 字符（用于判断是否中文）
local function has_cjk(s)
    if not s then return false end
    -- CJK Unicode range: U+4E00 - U+9FFF (基本汉字), UTF-8: \xE4-\xE9开头
    return s:match("[\228-\233]") ~= nil
end

-- ---------------------------------------------------------------------------
-- 网易云音乐歌词下载
-- API 参考: foo_openlyrics/src/sources/netease.cpp
-- ---------------------------------------------------------------------------

local NetEase = {}

function NetEase.search(artist, title)
    -- POST https://music.163.com/api/search/get?s={artist}+{title}&type=1&offset=0&sub=false&limit=5
    local query = fcc.url_encode(artist .. " " .. title)
    local url = "https://music.163.com/api/search/get?s=" .. query
                .. "&type=1&offset=0&sub=false&limit=5"

    local headers = {
        ["Referer"] = "https://music.163.com",
        ["Cookie"] = "appver=2.0.2",
        ["X-Real-IP"] = "202.96.0.0",
        ["Content-Type"] = "application/x-www-form-urlencoded",
    }

    local body, err = fcc.http_post(url, "", headers)
    if not body then return nil end

    local data = fcc.json_decode(body)
    if not data or type(data) ~= "table" then return nil end

    local result = data.result
    if not result or type(result) ~= "table" then return nil end

    local songs = result.songs
    if not songs or type(songs) ~= "table" then return nil end

    -- 收集搜索结果
    local results = {}
    for _, song in ipairs(songs) do
        local entry = {
            id = tostring(song.id),
            title = song.name or "",
            artist = "",
            album = "",
            duration = 0,
        }
        -- 获取歌手名
        if song.artists and song.artists[1] then
            entry.artist = song.artists[1].name or ""
        end
        if song.album then
            entry.album = song.album.name or ""
        end
        if song.duration then
            entry.duration = math.floor(song.duration / 1000)
        end
        results[#results + 1] = entry
    end

    return results
end

function NetEase.get_lyrics(song_id)
    -- POST https://music.163.com/api/song/lyric?tv=-1&kv=-1&lv=-1&os=pc&id={song_id}
    local url = "https://music.163.com/api/song/lyric?tv=-1&kv=-1&lv=-1&os=pc&id=" .. song_id

    local headers = {
        ["Referer"] = "https://music.163.com",
        ["Cookie"] = "appver=2.0.2",
        ["X-Real-IP"] = "202.96.0.0",
        ["Content-Type"] = "application/x-www-form-urlencoded",
    }

    local body, err = fcc.http_post(url, "", headers)
    if not body then return nil end

    local data = fcc.json_decode(body)
    if not data or type(data) ~= "table" then return nil end

    if data.lrc and data.lrc.lyric then
        return data.lrc.lyric
    end

    return nil
end

-- ---------------------------------------------------------------------------
-- QQ音乐歌词下载
-- API 参考: foo_openlyrics/src/sources/qqmusic.cpp
-- ---------------------------------------------------------------------------

local QQMusic = {}

function QQMusic.search(artist, title)
    -- GET https://c.y.qq.com/splcloud/fcgi-bin/smartbox_new.fcg?inCharset=utf-8&outCharset=utf-8&key={artist}+{title}
    local query = fcc.url_encode(artist .. " " .. title)
    local url = "https://c.y.qq.com/splcloud/fcgi-bin/smartbox_new.fcg"
                .. "?inCharset=utf-8&outCharset=utf-8&key=" .. query

    local headers = {
        ["Referer"] = "http://y.qq.com/portal/player.html",
    }

    local body, err = fcc.http_get(url, headers)
    if not body then return nil end

    local data = fcc.json_decode(body)
    if not data or type(data) ~= "table" then return nil end

    local song_obj = data.data
    if not song_obj or type(song_obj) ~= "table" then return nil end
    song_obj = song_obj.song
    if not song_obj or type(song_obj) ~= "table" then return nil end

    local itemlist = song_obj.itemlist
    if not itemlist or type(itemlist) ~= "table" then return nil end

    local results = {}
    for _, item in ipairs(itemlist) do
        local entry = {
            id = item.mid or "",
            title = item.name or "",
            artist = item.singer or "",
            album = "",
            duration = 0,
        }
        results[#results + 1] = entry
    end

    return results
end

function QQMusic.get_lyrics(song_mid)
    -- GET http://c.y.qq.com/lyric/fcgi-bin/fcg_query_lyric_new.fcg?g_tk=5381&format=json&inCharset=utf-8&outCharset=utf-8&songmid={song_mid}
    local url = "http://c.y.qq.com/lyric/fcgi-bin/fcg_query_lyric_new.fcg"
                .. "?g_tk=5381&format=json&inCharset=utf-8&outCharset=utf-8&songmid=" .. song_mid

    local headers = {
        ["Referer"] = "http://y.qq.com/portal/player.html",
    }

    local body, err = fcc.http_get(url, headers)
    if not body then return nil end

    local data = fcc.json_decode(body)
    if not data or type(data) ~= "table" then return nil end

    if data.lyric then
        -- QQ音乐歌词是 base64 编码的
        local decoded = fcc.base64_decode(data.lyric)
        if decoded and #decoded > 0 then
            return decoded
        end
    end

    return nil
end

-- ---------------------------------------------------------------------------
-- 匹配评分: 比较搜索结果与期望的歌手/标题
-- 返回分数 (越高越好)
-- ---------------------------------------------------------------------------

local function similarity(expected, actual)
    if not expected or not actual then return 0 end
    expected = expected:lower()
    actual = actual:lower()
    if expected == actual then return 100 end
    -- 包含关系
    if actual:find(expected, 1, true) then return 80 end
    if expected:find(actual, 1, true) then return 70 end
    -- 简单词匹配
    local score = 0
    for word in expected:gmatch("%S+") do
        if actual:find(word:lower(), 1, true) then score = score + 20 end
    end
    return math.min(score, 60)
end

local function best_match(results, expected_artist, expected_title)
    if not results or #results == 0 then return nil end

    local best = nil
    local best_score = -1

    for i, entry in ipairs(results) do
        local title_score = similarity(expected_title, entry.title)
        local artist_score = 0
        if expected_artist and #expected_artist > 0 then
            artist_score = similarity(expected_artist, entry.artist)
        end
        -- 歌手权重与标题相同（而非0.5倍），歌手不匹配时大幅降低总分
        local score = title_score + artist_score
        -- 如果有期望歌手但搜索结果歌手完全不匹配，施加重罚
        if expected_artist and #expected_artist > 0 and artist_score < 50 then
            score = score - 40
        end
        -- 偏好靠前的结果（API通常已经按相关性排序）
        score = score - (i - 1) * 2

        if score > best_score then
            best_score = score
            best = entry
        end
    end

    return best, best_score
end

-- ---------------------------------------------------------------------------
-- 核心搜索与下载逻辑
-- ---------------------------------------------------------------------------

-- 全局候选列表 (供 C++ 侧读取)
fcc._lyric_candidates = nil

-- 搜索歌词：用所有候选策略搜索，收集去重后的候选列表
-- 返回 JSON 字符串，供 C++ UI 弹出选择
function fcc.search_lyrics(music_path)
    if not music_path or music_path == "" then
        return fcc.json_encode({error = "no path"})
    end

    local candidates_info = parse_artist_title(music_path)
    if #candidates_info == 0 then
        return fcc.json_encode({error = "no title"})
    end

    fcc.log("开始搜索歌词，共 " .. #candidates_info .. " 个搜索策略")

    -- 收集所有搜索结果 (去重)
    local all_results = {}  -- {source="netease"/"qqmusic", id=, title=, artist=, score=}
    local seen = {}  -- 去重 key = source .. "_" .. id

    for _, cand in ipairs(candidates_info) do
        local search_artist = cand.artist or ""
        local search_title = cand.title
        fcc.log("搜索策略 [" .. cand.source .. "]: " .. search_artist .. " - " .. search_title)

        -- 网易云搜索
        local ne_results = NetEase.search(search_artist, search_title)
        if ne_results then
            for _, entry in ipairs(ne_results) do
                local key = "netease_" .. entry.id
                if not seen[key] then
                    seen[key] = true
                    local score = 0
                    local ts = similarity(search_title, entry.title)
                    local as = 0
                    if search_artist and #search_artist > 0 then
                        as = similarity(search_artist, entry.artist)
                    end
                    score = ts + as
                    if search_artist and #search_artist > 0 and as < 50 then
                        score = score - 40
                    end
                    all_results[#all_results + 1] = {
                        source = "netease",
                        id = entry.id,
                        title = entry.title,
                        artist = entry.artist,
                        score = score,
                    }
                end
            end
        end

        -- QQ音乐搜索
        local qq_results = QQMusic.search(search_artist, search_title)
        if qq_results then
            for _, entry in ipairs(qq_results) do
                local key = "qqmusic_" .. entry.id
                if not seen[key] then
                    seen[key] = true
                    local score = 0
                    local ts = similarity(search_title, entry.title)
                    local as = 0
                    if search_artist and #search_artist > 0 then
                        as = similarity(search_artist, entry.artist)
                    end
                    score = ts + as
                    if search_artist and #search_artist > 0 and as < 50 then
                        score = score - 40
                    end
                    all_results[#all_results + 1] = {
                        source = "qqmusic",
                        id = entry.id,
                        title = entry.title,
                        artist = entry.artist,
                        score = score,
                    }
                end
            end
        end
    end

    -- 按分数排序
    table.sort(all_results, function(a, b) return a.score > b.score end)

    -- 限制候选数量
    local max_candidates = 10
    if #all_results > max_candidates then
        -- 只保留分数 >= 30 的
        local filtered = {}
        for i, r in ipairs(all_results) do
            if i <= max_candidates and r.score >= 30 then
                filtered[#filtered + 1] = r
            end
        end
        all_results = filtered
    end

    -- 存储到全局供下载使用
    fcc._lyric_candidates = all_results

    fcc.log("搜索完成，共 " .. #all_results .. " 个候选结果")

    -- 返回 JSON
    return fcc.json_encode({
        candidates = all_results,
        music_path = music_path,
    })
end

-- 根据候选索引下载歌词
-- candidates_json: search_lyrics 返回的 JSON
-- index: 选择的候选索引 (1-based)
function fcc.download_lyrics_by_id(music_path, source, song_id)
    if not music_path or not source or not song_id then
        return false, "invalid params"
    end

    local lrc_path = get_lrc_path(music_path)

    local lyrics = nil
    if source == "netease" then
        lyrics = NetEase.get_lyrics(song_id)
    elseif source == "qqmusic" then
        lyrics = QQMusic.get_lyrics(song_id)
    end

    if lyrics and #lyrics > 0 then
        fcc.write_file(lrc_path, lyrics)
        fcc.log("歌词已保存(" .. source .. "): " .. lrc_path)
        fcc.show_toast("歌词已下载(" .. source .. ")")
        return true, source
    end

    fcc.log("获取歌词失败: " .. source .. " id=" .. song_id)
    return false, "no lyrics"
end

-- 下载歌词并保存到 .lrc 文件（自动选择最佳匹配，用于非交互式下载）
-- 返回 true/false 和描述字符串
function fcc.download_lyrics(music_path)
    if not music_path or music_path == "" then
        return false, "no path"
    end

    -- 检查是否已有 .lrc 文件
    local lrc_path = get_lrc_path(music_path)
    if fcc.file_exists(lrc_path) then
        return false, "lrc exists"
    end

    -- 搜索候选
    local json_str = fcc.search_lyrics(music_path)
    local data = fcc.json_decode(json_str)
    if not data or not data.candidates or #data.candidates == 0 then
        fcc.show_toast("未找到歌词")
        return false, "not found"
    end

    -- 自动选择策略：
    -- - 如果只有一个候选或最佳候选分数远超第二名 → 直接下载
    -- - 否则设置标志，等 on_update 弹窗让用户选择
    if #data.candidates == 1 then
        local best = data.candidates[1]
        fcc.log("唯一候选: " .. best.artist .. " - " .. best.title ..
                " (" .. best.source .. ", score=" .. best.score .. ")")
        return fcc.download_lyrics_by_id(music_path, best.source, best.id)
    end

    -- 检查是否有明显优势的最佳匹配
    local best = data.candidates[1]
    local second = data.candidates[2]
    if best.score >= 150 and best.score - second.score >= 50 then
        fcc.log("高置信匹配: " .. best.artist .. " - " .. best.title ..
                " (" .. best.source .. ", score=" .. best.score .. ")")
        return fcc.download_lyrics_by_id(music_path, best.source, best.id)
    end

    -- 多个候选 → 设置标志，on_update 中弹窗让用户选择
    fcc._lyric_select_path = music_path
    fcc._lyric_select_active = true
    fcc.log("共 " .. #data.candidates .. " 个候选，等待用户选择")
    return true, "pending selection"
end

-- ---------------------------------------------------------------------------
-- UI: 歌词候选选择弹窗 (通过 on_update 在主线程渲染)
-- ---------------------------------------------------------------------------

local function renderLyricSelection()
    if not fcc._lyric_select_active then return end
    local candidates = fcc._lyric_candidates
    if not candidates or #candidates == 0 then
        fcc._lyric_select_active = false
        return
    end

    local music_path = fcc._lyric_select_path or ""
    local lrc_path = get_lrc_path(music_path)

    -- 如果已有 .lrc 文件（用户可能通过其他途径下载了），关闭弹窗
    if fcc.file_exists(lrc_path) then
        fcc._lyric_select_active = false
        return
    end

    local ww, wh = fcc.viewer_get_screen_size()
    local win_w = 420
    local win_h = math.min(80 + #candidates * 36, wh * 0.7)
    local win_x = (ww - win_w) * 0.5
    local win_y = (wh - win_h) * 0.5

    fcc.ui_begin("选择歌词", true, win_x, win_y, win_w, win_h)
    fcc.ui_text("请选择要下载的歌词：")
    fcc.ui_separator()

    for i, cand in ipairs(candidates) do
        local label = string.format("%d. %s - %s  [%s]",
            i, cand.artist, cand.title, cand.source)
        if fcc.ui_button(label, -1, 0) then
            fcc.log("用户选择: " .. cand.artist .. " - " .. cand.title ..
                    " (" .. cand.source .. ")")
            fcc.download_lyrics_by_id(music_path, cand.source, cand.id)
            fcc._lyric_select_active = false
        end
        fcc.ui_same_line(0, 0)
    end

    fcc.ui_separator()
    if fcc.ui_button("取消", -1, 0) then
        fcc._lyric_select_active = false
    end

    fcc.ui_end()
end

-- ---------------------------------------------------------------------------
-- 事件注册
-- ---------------------------------------------------------------------------

-- on_update: 主线程回调，渲染候选选择弹窗
fcc.on_update(function(dt)
    renderLyricSelection()
end)

fcc.log("lrc.lua 歌词下载脚本已加载（手动模式 + 候选选择）")
