-- Episode Names: reads season and episode numbers out of file names, and
-- season numbers out of folder names. Built into EVO (#401); it was C code in
-- the player before. EVO lists the folders (USB or a network share) and picks
-- the next / previous file from these answers, so a new naming style only
-- needs a change here.
--
--   episodes(names)       -> one entry per name: {season, episode, show} or false
--   season_folders(names) -> one entry per name: the season number or false
--
-- `show` is the text before the marker, lower case letters and digits only:
-- EVO only steps between files of the same show.

local function is_sep(c) return c == " " or c == "." or c == "_" or c == "-" end
local function is_digit(c) return c ~= "" and c:match("%d") ~= nil end
local function is_alnum(c) return c ~= "" and c:match("%w") ~= nil end

local function skip_seps(s, i)
  while i <= #s and is_sep(s:sub(i, i)) do i = i + 1 end
  return i
end

-- Up to max_digits digits at s[i]: the number and the index after it, or nil.
local function read_num(s, i, max_digits)
  local j = i
  while j <= #s and is_digit(s:sub(j, j)) do
    if j - i >= max_digits then return nil, i end
    j = j + 1
  end
  if j == i then return nil, i end
  return tonumber(s:sub(i, j - 1)), j
end

local function parse(name)
  local s = tostring(name or ""):lower()
  local dot = s:match("^.*()%.")
  if dot and #s - dot + 1 <= 5 then s = s:sub(1, dot - 1) end   -- the extension

  for i = 1, #s do
    -- a marker starts a word
    if not (i > 1 and is_alnum(s:sub(i - 1, i - 1))) then
      local season, ep
      local j = i
      local c = s:sub(i, i)
      if s:sub(i, i + 5) == "season" then                        -- Season 1 Episode 2
        j = skip_seps(s, i + 6)
        season, j = read_num(s, j, 4)
        j = skip_seps(s, j)
        if season and s:sub(j, j + 6) == "episode" then
          j = skip_seps(s, j + 7)
          ep, j = read_num(s, j, 4)
        end
      elseif c == "s" then                                       -- S01E02, S01.E02
        season, j = read_num(s, i + 1, 4)
        j = skip_seps(s, j)
        if season and s:sub(j, j) == "e" then
          ep, j = read_num(s, j + 1, 4)
          -- S01E01E02 and S01E01-E02 are two episodes in one file: the last one counts
          while ep do
            local k = j
            if s:sub(k, k) == "-" then k = k + 1 end
            if s:sub(k, k) ~= "e" or not is_digit(s:sub(k + 1, k + 1)) then break end
            local more, k2 = read_num(s, k + 1, 4)
            if not more then break end
            ep, j = more, k2
          end
        end
      elseif is_digit(c) then                                    -- 1x02
        season, j = read_num(s, i, 2)
        if season and s:sub(j, j) == "x" then
          local start = j + 1
          ep, j = read_num(s, start, 3)
          -- two digits at least and nothing glued on: keeps 1920x1080 and x264 out
          if ep and (j - start < 2 or is_alnum(s:sub(j, j))) then ep = nil end
        else
          season = nil
        end
      end
      if season and ep then
        local show = s:sub(1, i - 1):gsub("[^%w]", "")
        return { season = season, episode = ep, show = show }
      end
    end
  end
  return false
end

-- "Season 02", "Series 2", "S2": the number; anything else false.
local function season_folder(name)
  local s = tostring(name or ""):lower()
  local j
  if s:sub(1, 6) == "season" or s:sub(1, 6) == "series" then
    j = skip_seps(s, 7)
  elseif s:sub(1, 1) == "s" then
    j = 2
  else
    return false
  end
  local n, k = read_num(s, j, 4)
  if n and (k > #s or not is_alnum(s:sub(k, k))) then return n end
  return false
end

function episodes(names)
  local out = {}
  for i, n in ipairs(names or {}) do out[i] = parse(n) end
  return out
end

function season_folders(names)
  local out = {}
  for i, n in ipairs(names or {}) do out[i] = season_folder(n) end
  return out
end
