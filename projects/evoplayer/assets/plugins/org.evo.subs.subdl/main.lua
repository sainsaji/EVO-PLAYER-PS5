-- SubDL: searches api.subdl.com. Built into EVO (#401).
-- The user's API key stays in EVO: evo.secret() gives a placeholder that
-- evo.http fills in for api.subdl.com only. No key set -> no rows.

local API = "https://api.subdl.com/api/v1/subtitles"
local DL = "https://dl.subdl.com"
local MAX_ROWS = 10

local function str(v)
  if type(v) == "string" and v ~= "" then return v end
  return nil
end

local function urlencode(s)
  return (s:gsub("[^%w%-_%.~]", function(c) return string.format("%%%02X", c:byte()) end))
end

-- search() answers nil when no key is set (EVO skips the site) and
-- {error = ...} when the site fails (not the plugin's fault).
function search(m)
  local key = evo.secret("subdl.api_key")
  if not key then return nil end
  local q = str(m.query) or str(m.title)
  if not q then return {} end
  local url = API .. "?api_key=" .. key .. "&film_name=" .. urlencode(q) .. "&subs_per_page=" .. MAX_ROWS
  if (m.season or 0) > 0 and (m.episode or 0) > 0 then
    url = url .. "&season_number=" .. m.season .. "&episode_number=" .. m.episode .. "&type=tv"
  end
  local r, err = evo.http.get(url)
  if not r then return { error = "request failed: " .. tostring(err) } end
  local ok, j = pcall(evo.json.decode, r.body)
  if not ok or type(j) ~= "table" then return { error = "reply was not JSON (HTTP " .. tostring(r.status) .. ")" } end
  if str(j.error) then evo.log("subdl:", j.error) end

  local rows = {}
  for _, it in ipairs(j.subtitles or {}) do
    if #rows >= MAX_ROWS then break end
    local path = str(it.url)
    if path then
      rows[#rows + 1] = {
        label = str(it.release_name) or q,
        lang = str(it.language) or "",
        url = DL .. path,
      }
    end
  end
  return rows
end

function download(c)
  return { url = c.url }
end
