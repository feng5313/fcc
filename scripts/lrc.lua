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
-- 格式: "Artist - Title.mp3" → artist="Artist", title="Title"
local function parse_artist_title(filepath)
    local name = get_basename(filepath)
    -- 尝试 "Artist - Title" 格式
    local artist, title = name:match("^(.+)%s*-%s*(.+)$")
    if artist and title then
        return artist:match("^%s*(.-)%s*$"), title:match("^%s*(.-)%s*$")
    end
    -- 无法分割，用整个文件名作为标题，无歌手
    return nil, name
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
        local score = similarity(expected_title, entry.title)
        if expected_artist then
            score = score + similarity(expected_artist, entry.artist) * 0.5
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
-- 核心下载逻辑
-- ---------------------------------------------------------------------------

-- 下载歌词并保存到 .lrc 文件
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

    local artist, title = parse_artist_title(music_path)
    if not title then return false, "no title" end

    local search_artist = artist or ""
    local search_title = title

    fcc.log("开始下载歌词: " .. search_artist .. " - " .. search_title)

    -- 策略: 中文优先从网易云音乐下载，然后QQ音乐
    -- 如果歌名/歌手含中文，优先网易；否则也先尝试网易

    -- 尝试网易云音乐
    local ne_results = NetEase.search(search_artist, search_title)
    if ne_results and #ne_results > 0 then
        local match = best_match(ne_results, search_artist, search_title)
        if match then
            fcc.log("网易云匹配: " .. match.artist .. " - " .. match.title .. " (id=" .. match.id .. ")")
            local lyrics = NetEase.get_lyrics(match.id)
            if lyrics and #lyrics > 0 then
                fcc.write_file(lrc_path, lyrics)
                fcc.log("歌词已保存(网易云): " .. lrc_path)
                fcc.show_toast("歌词已下载(网易云)")
                return true, "netease"
            end
        end
    end

    -- 尝试QQ音乐
    local qq_results = QQMusic.search(search_artist, search_title)
    if qq_results and #qq_results > 0 then
        local match = best_match(qq_results, search_artist, search_title)
        if match and match.id ~= "" then
            fcc.log("QQ音乐匹配: " .. match.artist .. " - " .. match.title .. " (mid=" .. match.id .. ")")
            local lyrics = QQMusic.get_lyrics(match.id)
            if lyrics and #lyrics > 0 then
                fcc.write_file(lrc_path, lyrics)
                fcc.log("歌词已保存(QQ音乐): " .. lrc_path)
                fcc.show_toast("歌词已下载(QQ音乐)")
                return true, "qqmusic"
            end
        end
    end

    fcc.log("未找到歌词: " .. search_artist .. " - " .. search_title)
    return false, "not found"
end

-- ---------------------------------------------------------------------------
-- 事件注册: 音乐文件加载时自动下载歌词
-- ---------------------------------------------------------------------------

fcc.on_image_loaded(function(source, w, h)
    if not source or source == "" then return end

    -- 仅处理音乐文件
    local lower = source:lower()
    local is_music = lower:match("%.mp3$") or lower:match("%.flac$") or
                     lower:match("%.wav$") or lower:match("%.m4a$") or
                     lower:match("%.ogg$") or lower:match("%.ape$") or
                     lower:match("%.opus$") or lower:match("%.wma$")

    if not is_music then return end

    -- 异步下载（在后台线程执行，不阻塞UI）
    -- 直接调用即可，因为 on_image_loaded 回调在独立线程中运行
    fcc.download_lyrics(source)
end)

fcc.log("lrc.lua 歌词下载脚本已加载")
