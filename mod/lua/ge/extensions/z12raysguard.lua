-- Z12 Rays's guard (loaded with the mod by scripts/z12rays/modScript.lua). The ray tracing builds on the game's screen-space
-- reflections pass: the reflections replace it, and the ray-traced scene's updates ride in it. BeamNG's quality presets
-- switch it off, every one of them (Ultra too); without it the ray tracing would carry on with a scene that no longer
-- updates. So while it is off the ray tracing is paused (the in-game switch's file, z12rays_rt_mode.txt "0": the game's own
-- effects) and a message says what to turn on; once it is on again the ray tracing comes back. Ambient occlusion and
-- dynamic reflections off only get a note: those parts keep the game's own version.
-- It also says when the ray tracing cannot be running at all: the game on Direct3D (Windows' default renderer: Z12 Rays is a
-- Vulkan layer, so nothing loads and nothing changes), or the module silent minutes after a level loaded on Vulkan (the
-- layer not loaded: an install the game does not see, a GPU without ray queries). Once per game each.
local M = {}
local paused = false   -- (this session's pause is the guard's, not the player's Ctrl+Alt+R)
local lastNote
local poll = 0
local adapterType      -- the game's renderer ('Vulkan', 'Direct3D11', ...), false when the game does not say
local rendererWarned = false
local sinceLoad        -- seconds since a level loaded on Vulkan, until the module has been checked for
local liveFrame0       -- the module's frame in z12rays_live.json when that level loaded (nil: no file)
local startChecked = false
local kStartWait = 180 -- (the first start after an install builds pipelines for about a minute; well past that)

-- a message on screen, and in beamng.log (a player's log then shows what they were told)
local function say(msg, secs, cat)
  ui_message(msg, secs, cat)
  log('W', 'z12rays', msg)
end

local function on(key, offValue)
  local v = settings.getValue(key)
  return v ~= false and v ~= 'false' and v ~= offValue
end

local function adapter()
  if adapterType == nil then
    local ok, t = pcall(function() return Engine.Render.getAdapterType() end)
    adapterType = ok and type(t) == 'string' and t or false
  end
  return adapterType
end

local function vulkan() local a = adapter(); return not a or a == 'Vulkan' end   -- (unknown: as before, assumed Vulkan)

local function liveFrame()
  local s = readFile('z12rays_live.json')
  if not s then return nil end
  local ok, t = pcall(jsonDecode, s, 'z12rays_live.json')
  return ok and type(t) == 'table' and t.frame or nil
end

local function check()
  if not vulkan() then return end   -- (no layer under Direct3D: no pause, no notes about passes it would replace)
  local ssr = on('PostFXSSREnabled') and on('PostFXSSRQuality', 'Off')
  if not ssr then
    if not paused or readFile('z12rays_rt_mode.txt') ~= '0' then   -- (also when switched back on by hand meanwhile)
      writeFile('z12rays_rt_mode.txt', '0')
      paused = true
      say('Z12 Rays ray tracing is paused: it needs Screen-space reflections on (Options > Graphics; the quality presets switch them off)', 15, 'z12raysguard')
    end
  elseif paused then
    writeFile('z12rays_rt_mode.txt', '1')
    paused = false
    say('Z12 Rays ray tracing is on again', 4, 'z12raysguard')
  end
  local missing = {}
  if not (on('PostFXSSAOGeneralEnabled') and on('PostFXSSAOGeneralQuality', 'Off')) then table.insert(missing, 'Ambient occlusion') end
  if not (on('GraphicDynReflectionEnabled') and on('GraphicDynReflectionQuality', 'Disabled')) then table.insert(missing, 'Dynamic reflections') end
  local note = table.concat(missing, ' and ')
  if note ~= lastNote then
    lastNote = note
    if note ~= '' then say('Z12 Rays: turn on ' .. note .. ' (Options > Graphics) for all of the ray tracing; until then those parts keep the game\'s own look', 10, 'z12raysguard2') end
  end
end

-- minutes after a level loaded on Vulkan, with the ray tracing wanted (Screen-space reflections on, the switch on): has the
-- module reported a frame? If not, the layer is not running
local function checkStarted()
  startChecked = true
  sinceLoad = nil
  if paused or readFile('z12rays_rt_mode.txt') == '0' then return end
  if liveFrame() ~= liveFrame0 then return end
  say('Z12 Rays ray tracing has not started on this PC. The Troubleshooting page at github.com/xssp12/z12rays/wiki lists the usual causes', 20, 'z12raysstart')
end

M.onExtensionLoaded = function()   -- (the game starts: the module counts only this game's switch file, ray tracing on; the file says so too)
  if readFile('z12rays_rt_mode.txt') == '0' then writeFile('z12rays_rt_mode.txt', '1') end
  check()
end
M.onSettingsChanged = check
M.onClientStartMission = function()   -- (a level loaded: the notes again, now that they can be seen)
  if not vulkan() then
    if not rendererWarned then
      rendererWarned = true
      say('Z12 Rays ray tracing needs the game\'s Vulkan renderer, and this game runs on ' .. adapter() .. '. Start the game with "Launch (Vulkan renderer)" in its launcher, or add -gfx vk to its Steam launch options', 20, 'z12raysrenderer')
    end
    return
  end
  lastNote = nil
  check()
  if not readFile('z12rays_menu_seen.txt') then   -- (until the menu has been opened once: where the settings are)
    say('Z12 Rays ray tracing: Ctrl+Alt+J opens its menu (on/off, quality, every setting)', 8, 'z12raysmenuhint')
  end
  if not startChecked then
    -- (the module writes its live status while z12rays_debug_view.txt is from this game; the menu writes it when it loads)
    if not rawget(_G, 'z12raysmenu') then writeFile('z12rays_debug_view.txt', '0') end
    liveFrame0 = liveFrame()
    sinceLoad = 0
  end
end
M.onUpdate = function(dtReal)   -- (and every 2 s: a setting changed without the hook, or the switch pressed while paused)
  poll = poll + dtReal
  if poll >= 2 then poll = 0; check() end
  if sinceLoad then
    sinceLoad = sinceLoad + dtReal
    if sinceLoad >= kStartWait then checkStarted() end
  end
end

return M
