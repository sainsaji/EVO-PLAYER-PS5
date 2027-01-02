-- Skip From Chapters: reads the file's chapter titles (EVO passes them in
-- m.chapters = {{title, start}, ...}) and marks intros and credits for the
-- skip button. Built into EVO (#401); it was C code in the player before.
-- No network. Add words to the tables below to catch other naming styles.

local INTRO = { intro = true, opening = true, op = true, recap = true }
local OUTRO = { credits = true, ending = true, ed = true, outro = true }

local MIN_LEN = 3          -- seconds: shorter chapters are markers, not stretches
local MAX_INTRO = 600      -- an "Opening" that runs 30 min is a scene, not titles

-- "intro", "credits" or nil: whole words, any case ("OP 1" yes, "Operation" no).
local function kind_of(title)
  for w in tostring(title or ""):lower():gmatch("%a+") do
    if INTRO[w] then return "intro" end
    if OUTRO[w] then return "credits" end
  end
  return nil
end

function markers(m)
  local ch = m.chapters
  if type(ch) ~= "table" or #ch == 0 then return {} end
  local dur = tonumber(m.duration) or 0
  local out = {}
  for i, c in ipairs(ch) do
    local kind = kind_of(c.title)
    local a = tonumber(c.start) or 0
    local nx = ch[i + 1]
    local b = nx and tonumber(nx.start) or dur
    if kind and b and b - a >= MIN_LEN and not (kind == "intro" and b - a > MAX_INTRO) then
      out[#out + 1] = { kind = kind, start = a, stop = b }
    end
  end
  return out
end
