-- OpenSubtitles: searches api.opensubtitles.com (by file hash, else by name)
-- and does the two-step download. Built into EVO (#401).
--
-- The API key and the login token stay in EVO. evo.secret() returns
-- placeholders; evo.http swaps them in for api.opensubtitles.com only. EVO
-- logs in with the account saved in Settings when the token is first used,
-- and again if the site says it expired.

local API = "https://api.opensubtitles.com/api/v1"
local MAX_ROWS = 10

local function str(v)
  if type(v) == "string" and v ~= "" then return v end
  return nil
end

local function urlencode(s)
  return (s:gsub("[^%w%-_%.~]", function(c) return string.format("%%%02X", c:byte()) end))
end

local function headers(key)
  return { ["Api-Key"] = key, ["User-Agent"] = "EVOPlayer v" .. tostring(evo.version) }
end

-- search() answers nil when no key is set (EVO skips the site) and
-- {error = ...} when the site fails. download() shows a toast and answers nil
-- on the expected failures (no account, daily limit): error() would count
-- towards stopping the plugin for the session.
function search(m)
  local key = evo.secret("opensubtitles.api_key")
  if not key then return nil end
  local url
  if str(m.moviehash) and not str(m.query) then
    url = API .. "/subtitles/?moviehash=" .. m.moviehash
  else
    local q = str(m.query) or str(m.title)
    if not q then return {} end
    url = API .. "/subtitles/?query=" .. urlencode(q)
  end
  url = url .. "&subs_per_page=" .. MAX_ROWS
  if (m.season or 0) > 0 and (m.episode or 0) > 0 then
    url = url .. "&season_number=" .. m.season .. "&episode_number=" .. m.episode
  end
  local r, err = evo.http.get(url, headers(key))
  if not r then return { error = "request failed: " .. tostring(err) } end
  local ok, j = pcall(evo.json.decode, r.body)
  if not ok or type(j) ~= "table" then return { error = "reply was not JSON (HTTP " .. tostring(r.status) .. ")" } end

  local rows = {}
  for _, it in ipairs(j.data or {}) do
    if #rows >= MAX_ROWS then break end
    local a = type(it.attributes) == "table" and it.attributes or nil
    local f0 = a and type(a.files) == "table" and a.files[1] or nil
    local fid = f0 and tonumber(f0.file_id)
    if fid then
      local lang = a.language
      if type(lang) == "table" then lang = lang.language_code end
      rows[#rows + 1] = {
        label = str(a.release) or str(f0.file_name) or "OpenSubtitles",
        lang = str(lang) or "",
        file_id = fid,
      }
    end
  end
  return rows
end

function download(c)
  local key = evo.secret("opensubtitles.api_key")
  local token = evo.secret("opensubtitles.token")
  if not key or not token then
    evo.toast("OpenSubtitles", "Add your OpenSubtitles key and account in Settings")
    return nil
  end
  local h = headers(key)
  h["Authorization"] = "Bearer " .. token
  local body = evo.json.encode({ file_id = math.tointeger(c.file_id) or c.file_id })
  local r, err = evo.http.post(API .. "/download", body, h)
  if not r then
    evo.log("download request failed:", err)
    evo.toast("OpenSubtitles", "Login failed - check the user and password")
    return nil
  end
  if r.status == 406 then
    evo.toast("OpenSubtitles", "Daily download limit reached")
    return nil
  end
  if r.status ~= 200 then
    evo.toast("OpenSubtitles", "Download failed (HTTP " .. tostring(r.status) .. ")")
    return nil
  end
  local ok, j = pcall(evo.json.decode, r.body)
  if not ok or type(j) ~= "table" or not str(j.link) then
    evo.toast("OpenSubtitles", "Download failed (no link)")
    return nil
  end
  return { url = j.link }
end
