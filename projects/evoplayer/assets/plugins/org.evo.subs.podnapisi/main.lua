-- Podnapisi: searches podnapisi.net's JSON API. Keyless. Built into EVO
-- (#401); also a worked example of a `subtitles` plugin. EVO downloads the
-- zip itself: download() only hands back its URL.

local SITE = "https://www.podnapisi.net"
local MAX_ROWS = 12

local function str(v)
  if type(v) == "string" and v ~= "" then return v end
  return nil
end

local function urlencode(s)
  return (s:gsub("[^%w%-_%.~]", function(c) return string.format("%%%02X", c:byte()) end))
end

function search(m)
  local q = str(m.query) or str(m.title)
  if not q then return {} end
  local url = SITE .. "/subtitles/search/advanced?keywords=" .. urlencode(q)
  if (m.season or 0) > 0 and (m.episode or 0) > 0 then
    url = url .. "&seasons=" .. m.season .. "&episodes=" .. m.episode
  elseif (m.year or 0) > 0 then
    url = url .. "&year=" .. m.year
  end
  -- A site problem is returned as {error = ...}: EVO then says the sites did
  -- not answer, and the plugin is not blamed (error() would count towards
  -- stopping it for the session).
  local r, err = evo.http.get(url, { Accept = "application/json" })
  if not r then return { error = "request failed: " .. tostring(err) } end
  if r.status ~= 200 then return { error = "HTTP " .. tostring(r.status) } end
  local ok, j = pcall(evo.json.decode, r.body)
  if not ok or type(j) ~= "table" then return { error = "reply was not JSON" } end

  local rows, seen = {}, {}
  for _, it in ipairs(j.data or {}) do
    if #rows >= MAX_ROWS then break end
    local id = it.id
    if type(id) == "number" then id = string.format("%d", id) end
    if str(id) and not seen[id] then
      seen[id] = true
      local label = type(it.releases) == "table" and str(it.releases[1]) or nil
      label = label or (type(it.movie) == "table" and str(it.movie.title)) or q
      rows[#rows + 1] = {
        label = label,
        lang = str(it.language) or "",
        url = SITE .. "/subtitles/" .. id .. "/download",
      }
    end
  end
  return rows
end

function download(c)
  return { url = c.url }
end
