-- Z12 Rays's guard (loaded with the mod by scripts/z12rays/modScript.lua). The ray tracing builds on the game's screen-space
-- reflections pass: the reflections replace it, and the ray-traced scene's updates ride in it. BeamNG's quality presets
-- switch it off, every one of them (Ultra too); without it the ray tracing would carry on with a scene that no longer
-- updates. So while it is off the ray tracing is paused (the in-game switch's file, z12rays_rt_mode.txt "0": the game's own
-- effects) and a message says what to turn on; once it is on again the ray tracing comes back. Ambient occlusion and
-- dynamic reflections off only get a note: those parts keep the game's own version.
local M = {}
local paused = false   -- (this session's pause is the guard's, not the player's Ctrl+Alt+R)
local lastNote
local poll = 0

local function on(key, offValue)
  local v = settings.getValue(key)
  return v ~= false and v ~= 'false' and v ~= offValue
end

local function check()
  local ssr = on('PostFXSSREnabled') and on('PostFXSSRQuality', 'Off')
  if not ssr then
    if not paused or readFile('z12rays_rt_mode.txt') ~= '0' then   -- (also when switched back on by hand meanwhile)
      writeFile('z12rays_rt_mode.txt', '0')
      paused = true
      ui_message('Z12 Rays ray tracing is paused: it needs Screen-space reflections on (Options > Graphics; the quality presets switch them off)', 15, 'z12raysguard')
    end
  elseif paused then
    writeFile('z12rays_rt_mode.txt', '1')
    paused = false
    ui_message('Z12 Rays ray tracing is on again', 4, 'z12raysguard')
  end
  local missing = {}
  if not (on('PostFXSSAOGeneralEnabled') and on('PostFXSSAOGeneralQuality', 'Off')) then table.insert(missing, 'Ambient occlusion') end
  if not (on('GraphicDynReflectionEnabled') and on('GraphicDynReflectionQuality', 'Disabled')) then table.insert(missing, 'Dynamic reflections') end
  local note = table.concat(missing, ' and ')
  if note ~= lastNote then
    lastNote = note
    if note ~= '' then ui_message('Z12 Rays: turn on ' .. note .. ' (Options > Graphics) for all of the ray tracing; until then those parts keep the game\'s own look', 10, 'z12raysguard2') end
  end
end

M.onExtensionLoaded = function()   -- (the game starts: the module counts only this game's switch file, ray tracing on; the file says so too)
  if readFile('z12rays_rt_mode.txt') == '0' then writeFile('z12rays_rt_mode.txt', '1') end
  check()
end
M.onSettingsChanged = check
M.onClientStartMission = function()   -- (a level loaded: the notes again, now that they can be seen)
  lastNote = nil
  check()
  if not readFile('z12rays_menu_seen.txt') then   -- (until the menu has been opened once: where the settings are)
    ui_message('Z12 Rays ray tracing: Ctrl+Alt+J opens its menu (on/off, quality, every setting)', 8, 'z12raysmenuhint')
  end
end
M.onUpdate = function(dtReal)   -- (and every 2 s: a setting changed without the hook, or the switch pressed while paused)
  poll = poll + dtReal
  if poll >= 2 then poll = 0; check() end
end

return M
