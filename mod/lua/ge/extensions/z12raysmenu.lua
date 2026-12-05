-- Z12 Rays ray tracing menu (in game, Ctrl+Alt+J): the ray tracing switch, what each part costs on this machine, quality
-- presets, every setting by topic, all of the module's settings in one list, and the debugger. Changes apply within a
-- second: the menu keeps its settings in z12rays_settings.txt in this user folder (key=value, the module's rt_* keys, ending
-- with a "# end" line), which the module reads over z12rays.conf. The module publishes every key it reads with its default and
-- z12rays.conf's values (z12rays_config.json) and its live status (z12rays_live.json) while this extension is loaded (it writes
-- z12rays_debug_view.txt when it loads). Console: extensions.load('z12raysmenu') then z12raysmenu.toggle()
local M = {}
local im = ui_imgui

local SETTINGS = 'z12rays_settings.txt'
local open = im.BoolPtr(false)
local wantTab = nil            -- (a tab to select on the next frame: z12raysdebug.toggle() opens the debugger)
local menu = {}                -- the menu's settings: key -> text, as in z12rays_settings.txt
local sizedScale = nil         -- (the text size the window was last sized for)
local menuScale = 100          -- the menu's text size in % (menu_scale in the same file: not an rt_ key, the module skips it)
local cfg = { defaults = {}, conf = {} }   -- from the module (z12rays_config.json)
local cfgSeen = false
local live, liveAge, poll, cfgPoll, beat = nil, 999, 0, 0, 0
local dirty, sinceSave = false, 0
local rtOn = im.BoolPtr(true)
local rtHold = 0               -- (after a click: the module's status catches up within a second; until then the click stands)
local ptrs = {}
local filter = im.ArrayChar(64)
local note = im.ArrayChar(256)
local view = im.IntPtr(0)
local requested = 0

local grey = im.ImVec4(0.62, 0.62, 0.66, 1)
local green = im.ImVec4(0.45, 0.9, 0.5, 1)
local amber = im.ImVec4(1, 0.75, 0.3, 1)
local red = im.ImVec4(1, 0.4, 0.4, 1)
local accent = im.ImVec4(0.26, 0.52, 0.86, 1)

-- settings ------------------------------------------------------------------------------------------------------------

local function parse(s)
  if s == nil then return nil end
  if type(s) == 'number' then return s end
  if s == 'true' or s == 'on' then return 1 end
  if s == 'false' or s == 'off' then return 0 end
  return tonumber(s)
end

-- the value without the menu's own setting: z12rays.conf's, else the module's default, else the menu's copy of it
local function baseValue(k, fallback)
  local c = parse(cfg.conf[k])
  if c ~= nil then return c, 'z12rays.conf' end
  if cfg.defaults[k] ~= nil then return cfg.defaults[k], 'default' end
  return fallback or 0, 'default'
end

local function value(k, fallback)
  local m = parse(menu[k])
  if m ~= nil then return m, 'menu' end
  return baseValue(k, fallback)
end

local function set(k, v)
  v = math.floor(v + 0.5)
  -- (the same as without it: no line. Only once the module has said its default (z12rays_config.json) or z12rays.conf sets it: before,
  -- the menu's fallback 0 counted as the default, and a switch turned off wrote nothing and ticked itself again)
  local known = parse(cfg.conf[k]) ~= nil or cfg.defaults[k] ~= nil
  if known and v == baseValue(k) then menu[k] = nil else menu[k] = tostring(v) end
  dirty = true
end

local function reset(k) menu[k] = nil; dirty = true end

local function save()
  local keys = {}
  for k in pairs(menu) do keys[#keys + 1] = k end
  table.sort(keys)
  local lines = { '# Z12 Rays ray tracing: settings from the in-game menu (Ctrl+Alt+J). They override z12rays.conf; delete this file to go back to it.' }
  for _, k in ipairs(keys) do lines[#lines + 1] = k .. '=' .. menu[k] end
  if menuScale ~= 100 then lines[#lines + 1] = 'menu_scale=' .. menuScale end
  lines[#lines + 1] = '# end'   -- (the module reads the file only whole: up to this line)
  if writeFile(SETTINGS, table.concat(lines, '\n') .. '\n') then dirty, sinceSave = false, 0
  else sinceSave = -2 end   -- (not written: still dirty, tried again in 2 s)
end

local function load()
  menu = {}
  local s = readFile(SETTINGS)
  if not s then return end
  for line in s:gmatch('[^\r\n]+') do
    local k, v = line:match('^%s*(rt_[%w_]+)%s*=%s*(.-)%s*$')
    if k and v ~= '' then menu[k] = v end
    local ms = line:match('^%s*menu_scale%s*=%s*(%d+)')
    if ms then menuScale = math.max(75, math.min(300, tonumber(ms))) end
  end
end

local function readJson(name)
  local s = readFile(name)
  if not s then return nil end
  local ok, t = pcall(jsonDecode, s, name)
  if ok and type(t) == 'table' then return t end
end

local function readLive()
  local t = readJson('z12rays_live.json')
  if t then
    local advanced = live ~= nil and t.frame ~= live.frame   -- (a first read can be an earlier game's file: live once its frame moves)
    if advanced then liveAge = 0 end
    live = t
    if advanced and t.rt_on ~= nil and rtHold <= 0 then rtOn[0] = t.rt_on ~= 0 end
  end
end

local function readConfig()
  local t = readJson('z12rays_config.json')
  if t then
    cfg.defaults = type(t.defaults) == 'table' and t.defaults or {}
    cfg.conf = type(t.conf) == 'table' and t.conf or {}
    cfgSeen = true
  end
end

-- what the menu shows: by topic, each with what it does and (where measured) what it costs. Costs: the driver's seat at
-- 3840 x 2160 output on an RTX 3090 Ti; they vary with the scene and the GPU (the Overview tab shows this machine's)
local function toggle(k, label, tip, def, extra) local e = extra or {}; e.k, e.kind, e.label, e.tip, e.def = k, 'toggle', label, tip, def; return e end
local function choice(k, label, tip, def, options, extra) local e = extra or {}; e.k, e.kind, e.label, e.tip, e.def, e.options = k, 'choice', label, tip, def, options; return e end
local function slider(k, label, tip, def, lo, hi, fmt, extra) local e = extra or {}; e.k, e.kind, e.label, e.tip, e.def, e.lo, e.hi, e.fmt = k, 'slider', label, tip, def, lo, hi, fmt; return e end
local function on(k, fallback) return function() return value(k, fallback) ~= 0 end end

local tabs = {
  { name = 'Lighting', sections = {
    { 'Ambient occlusion', {
      toggle('rt_ao', 'Ray-traced ambient occlusion', 'The soft darkening where surfaces meet, in corners and under things, traced against the real geometry. Off: the game\'s own screen-space AO. The costliest part: about 4-6 ms.', 1),
      choice('rt_ao_mode', 'Short range from', 'Where the close-up occlusion comes from. Long-range sky visibility and bounce light stay ray traced either way. The game\'s horizon search measured no faster.', 0,
        { { 0, 'Rays' }, { 1, 'The game\'s screen-space search' } }, { needs = on('rt_ao', 1) }),
      slider('rt_ao_radius_cm', 'Radius', 'How far the occlusion looks for nearby surfaces. The game\'s own uses 50 cm; at 2 m a car\'s cabin is dark everywhere.', 50, 10, 200, '%d cm', { needs = on('rt_ao', 1) }),
      choice('rt_ao_rays', 'Rays per pixel', 'The game\'s denoiser smooths 2. Four cost a forest 1-2 ms for no visible change.', 2, { { 1, '1' }, { 2, '2' }, { 4, '4' } }, { needs = on('rt_ao', 1) }),
    } },
    { 'Bounce light and sky', {
      toggle('rt_gi', 'Bounce light', 'Light bouncing off surfaces: a sunlit wall lighting the street, the road lighting a car\'s underside, colour bleeding between them. Off: flatter lighting, about 4-5 ms less.', 1),
      slider('rt_gi_strength_pct', 'Bounce strength', 'How strong the bounced light is.', 100, 0, 200, '%d %%', { needs = on('rt_gi', 1) }),
      slider('rt_gi_range_m', 'Bounce range', 'How far the bounce rays look for surfaces that light a point.', 40, 5, 100, '%d m', { needs = on('rt_gi', 1) }),
      choice('rt_gi_half', 'Bounce resolution', 'Half resolution is finer than the default quarter and costs more.', 0, { { 0, 'Quarter' }, { 1, 'Half' } }, { needs = on('rt_gi', 1) }),
      choice('rt_sky_vis', 'Long-range sky visibility', 'How much open sky each point sees past nearby objects: the dimming under a bridge, in a tunnel or under a car roof. Off: an open-sky look under cover, about 1-3 ms less.', 4,
        { { 4, 'On' }, { 0, 'Off' } }, { needs = on('rt_gi', 1) }),
      toggle('rt_own', 'Sky light through bounce rays', 'The sky\'s light arrives through the open directions the bounce rays find, and glossy surfaces get the long-range sky occlusion too.', 1, { needs = on('rt_gi', 1) }),
      toggle('rt_emissive_gi', 'Glowing surfaces give light', 'Signs, screens and lit windows without a lamp of their own light what is near them.', 1, { needs = on('rt_gi', 1) }),
      toggle('rt_foliage_sss', 'Sunlight through leaves', 'Rays that meet leaves let the sun through them, as the game\'s own leaves do. Off by default: about 0.5 ms in a forest for no visible change.', 0),
    } },
  } },
  { name = 'Shadows', sections = {
    { 'Sun', {
      toggle('rt_sun', 'Ray-traced sun shadows', 'Sharp at contact, softer with distance, no shadow-map cascades or their edges. Off: the game\'s shadow maps. About 0.5-1 ms.', 1),
      slider('rt_sun_terrain_m', 'Terrain shadow reach', 'Terrain farther than this along a sun ray casts no ray-traced shadow (0: any distance).', 100, 0, 1000, '%d m', { needs = on('rt_sun', 1) }),
      choice('rt_shadow_skip', 'The game\'s sun shadow maps', 'They are not drawn while everything that reads them is ray traced. With traffic about the game still reads them for some cars, so by default they are drawn then.', 1,
        { { 0, 'Always drawn' }, { 1, 'Skipped without traffic' }, { 2, 'Always skipped' } }),
    } },
    { 'Street lamps and headlights', {
      choice('rt_local_shadows', 'Lamp shadows', 'Shadows of street lamps, headlights and other local lights.', 2,
        { { 0, 'The game\'s shadow maps only' }, { 1, 'Ray traced where the game has none' }, { 2, 'Ray traced for every light' } }),
      choice('rt_local_rays', 'Shadow rays per pixel', 'With 1, only the strongest light at each pixel casts a shadow: about 1 ms less at night, grainier lamp shadows.', 2, { { 1, '1' }, { 2, '2' } }),
    } },
    { 'Glass, water and smoke', {
      toggle('rt_translucent', 'Ray-traced sun shadows on them', 'Forward-lit surfaces (glass, water, particles) take the ray-traced sun shadow too. Off: the game\'s shadow maps there.', 1),
      choice('rt_translucent_local', 'Lamp shadow rays on them', 'Shadow rays per pixel for lamps on glass, water and smoke. None: lamps light them unshadowed, as the game does (about 2 ms less measured).', 2,
        { { 0, 'None' }, { 1, '1' }, { 2, '2' } }),
    } },
  } },
  { name = 'Reflections', sections = {
    { 'Surfaces', {
      toggle('rt_sssr', 'Ray-traced reflections', 'Every glossy surface reflects the scene, including what is off screen or behind other objects. Off: the game\'s screen-space reflections. About 2-3 ms.', 1),
      choice('rt_reflect_per_pixel', 'Reflection rays', 'Near-mirrors only is cheaper; rougher surfaces (car paint, wet roads) then keep the game\'s sampling.', 2,
        { { 2, 'Every glossy pixel' }, { 1, 'Near-mirrors only' }, { 0, 'The game\'s sample pattern' } }, { needs = on('rt_sssr', 1) }),
    } },
    { 'Car mirrors and glass', {
      toggle('rt_mirrors', 'Ray-traced car mirrors', 'Door and interior mirrors show a traced reflection instead of the game\'s coarse cubemap captured around the car. About 1.3 ms.', 1),
      toggle('rt_glass', 'Ray-traced glass reflections', 'Smooth glass (windscreens, shop windows) reflects the traced scene instead of the game\'s cubemap. About 2-3 ms from the driver\'s seat.', 1),
      toggle('rt_glass_share', 'One glass ray per 2 x 2 pixels', 'A different pixel of each block traces each frame and the game\'s anti-aliasing blends them: 0.2-1.6 ms less, but reflections on glass look blocky while driving.', 0, { needs = on('rt_glass', 1) }),
      { kind = 'bit', k = 'rt_glass_cheap', bit = 1, invert = true, def = 1, label = 'Lamps in glass by day', needs = on('rt_glass', 1),
        tip = 'Lamps light what glass reflects while the sun is up too. Off (default): by day only where the reflected spot sees neither sun nor sky (tunnels, car parks); in daylight their light is invisible in a 4-15 % reflection, and their loop cost up to 1.5 ms.' },
    } },
    { 'Texture detail', {
      slider('rt_aniso', 'Sharpness at a slant', 'How sharp textures stay in reflections seen at a slant (the road in the mirrors): 1 blurs them, higher keeps road markings readable but shows more grain while driving.', 3, 1, 8, '%d'),
    } },
    { 'Reflection capture', {
      choice('rt_cube', 'Cubemap around the car', 'The cubemap the game captures around the car (in the paint, and wherever a reflection ray finds nothing) traced instead of drawn by the game.', 0,
        { { 0, 'The game\'s' }, { 1, 'Ray traced' } }),
      slider('rt_cube_div', 'Capture detail', 'One ray per N x N texels of each face (lower: finer, costlier).', 4, 1, 8, 'N = %d', { needs = function() return value('rt_cube', 0) ~= 0 end }),
    } },
  } },
  { name = 'Image', sections = {
    { 'Fog', {
      choice('rt_fog', 'Fog lighting', 'Fog and haze lit with the ray-traced sun visibility (light shafts, shadowed fog under cover) and local lights. The game\'s: about 1.7 ms less.', 1,
        { { 1, 'Ray traced, with lamps' }, { 4, 'Ray traced, sun only' }, { 0, 'The game\'s' } }),
    } },
    { 'Exposure and tone', {
      toggle('rt_meter', 'Centre-weighted exposure', 'Auto exposure metered around the centre of the view, as eyes adapt to what they look at. Off: the game\'s near-flat metering.', 1),
      choice('rt_tonemap', 'Tone mapping', 'Z12 Rays\'s local adaptation keeps detail in bright skies and dark cabins at once; the sliders below apply to it.', 2,
        { { 2, 'Z12 Rays\'s local adaptation' }, { 1, 'The game\'s local exposure' }, { 0, 'The game\'s, untouched' } }),
      slider('rt_tm_shadow_pct', 'Shadow contrast', 'Contrast below middle grey (the game: 90 %).', 90, 50, 100, '%d %%', { needs = function() return value('rt_tonemap', 2) == 2 end }),
      slider('rt_tm_high_pct', 'Highlight contrast', 'Contrast above middle grey (the game: 90 %). Lower keeps a sunlit street readable from a dark cabin but washes the view out.', 80, 50, 100, '%d %%', { needs = function() return value('rt_tonemap', 2) == 2 end }),
      slider('rt_tm_detail_pct', 'Local detail', 'How strongly local detail is kept.', 100, 10, 200, '%d %%', { needs = function() return value('rt_tonemap', 2) == 2 end }),
      slider('rt_tm_hue_pct', 'Bright lights keep their colour', 'Saturated lights brighter than the display keep their colour instead of bleaching white (100 %: flat).', 60, 0, 100, '%d %%', { needs = function() return value('rt_tonemap', 2) == 2 end }),
      slider('rt_tm_red_pct', 'Signal red', 'Red tail, brake and traffic lights pulled toward a pure signal red (0: the game\'s lamp colour).', 0, 0, 100, '%d %%', { needs = function() return value('rt_tonemap', 2) == 2 end }),
    } },
    { 'Night', {
      slider('rt_exp_night_cev', 'Night brightness', 'Opens night scenes up (0: the game\'s exposure). A display in a lit room needs night brighter than a dark one.', 250, 0, 400, '%d', { cev = true }),
      slider('rt_exp_protect_pct', 'Lamps bloom at night', 'How much of the game\'s highlight protection fades at full night: lamps bloom instead of dimming the street around them.', 100, 0, 100, '%d %%'),
      toggle('rt_tm_mesopic', 'Night vision', 'Below about 3 cd/m2 colours fade toward a bluish grey, as rods take over from cones.', 1),
    } },
  } },
  { name = 'World', sections = {
    { 'Ray-traced world', {
      slider('rt_static_radius', 'World radius', 'How far around the camera the world is in the ray-traced scene. Farther: distant reflections and shadows, more GPU memory, longer rebuilds.', 1500, 1000, 6000, '%d m'),
      toggle('rt_road_layer', 'Road layer between rebuilds', 'Road surfaces and markings the game draws between scene rebuilds join the scene in a layer of their own (markings behind the car in the mirrors).', 1),
      toggle('rt_static_carry', 'Keep roads behind the camera', 'Road surfaces of the last scene that the game no longer draws (behind the camera) are carried into the next one.', 1),
      toggle('rt_static_props', 'Still objects join the world', 'Parked cars, signs and props that stand still are built into the world scene instead of every frame.', 1),
    } },
  } },
}

local byKey = {}
for _, t in ipairs(tabs) do for _, s in ipairs(t.sections) do for _, e in ipairs(s[2]) do byKey[e.k] = byKey[e.k] or e end end end

-- quality presets: what each turns down from the tuned defaults (Ultra)
local presets = {
  { name = 'Performance', keys = { rt_local_rays = 1, rt_translucent_local = 0, rt_sky_vis = 0, rt_reflect_per_pixel = 1, rt_fog = 4, rt_gi = 0, rt_glass = 0 },
    desc = 'Balanced, and no bounce light or glass reflections (about 4-5 and 2-3 ms). Flatter light; windows show the game\'s cubemap.' },
  { name = 'Balanced', keys = { rt_local_rays = 1, rt_translucent_local = 0, rt_sky_vis = 0, rt_reflect_per_pixel = 1, rt_fog = 4 },
    desc = 'High, and no long-range sky visibility (about 1-3 ms), unshadowed lamps on glass (about 2 ms), traced reflections on near-mirrors only, fog lit by the sun alone.' },
  { name = 'High', keys = { rt_local_rays = 1, rt_translucent_local = 1 },
    desc = 'One shadow ray per pixel for lamps, on glass too: about 1 ms less at night, grainier lamp shadows.' },
  { name = 'Ultra', keys = {}, desc = 'Everything as tuned (the default).' },
}
local presetKeys = {}
for _, p in ipairs(presets) do for k in pairs(p.keys) do presetKeys[k] = true end end
local function presetValue(p, k) if p.keys[k] ~= nil then return p.keys[k] end; return cfg.defaults[k] or (byKey[k] and byKey[k].def) or 0 end
local function activePreset()
  for _, p in ipairs(presets) do
    local all = true
    for k in pairs(presetKeys) do if value(k, byKey[k] and byKey[k].def) ~= presetValue(p, k) then all = false; break end end
    if all then return p end
  end
end
local function applyPreset(p)
  for k in pairs(presetKeys) do set(k, presetValue(p, k)) end
end

-- widgets ---------------------------------------------------------------------------------------------------------------

local scale = 1   -- the menu's text size (menu_scale in z12rays_settings.txt, a percentage; the module reads only rt_* keys)
local function px(v) return v * scale end

local function colored(col, text)   -- (wrapped at the window's edge)
  im.PushTextWrapPos(0)
  im.TextColored(col, (text:gsub('%%', '%%%%')))
  im.PopTextWrapPos()
end
local function dim(text) colored(grey, text) end   -- (secondary text in grey: the game's theme draws disabled text in red, which read as errors)

local function tooltip(text)
  if im.IsItemHovered() then
    im.BeginTooltip()
    im.PushTextWrapPos(px(380))
    im.TextUnformatted(text)
    im.PopTextWrapPos()
    im.EndTooltip()
  end
end

local function help(text)
  im.SameLine()
  dim('(?)')
  tooltip(text)
end

local function ptr(k, kind, v)
  local p = ptrs[k .. kind]
  if not p then
    p = kind == 'bool' and im.BoolPtr(false) or kind == 'float' and im.FloatPtr(0) or im.IntPtr(0)
    ptrs[k .. kind] = p
  end
  if kind == 'bool' then p[0] = v elseif not im.IsAnyItemActive() or p[0] == nil then p[0] = v end
  return p
end

local function settingRow(e)
  local v, src = value(e.k, e.def)
  local disabled = e.needs and not e.needs() or false
  im.TableNextRow()
  im.TableSetColumnIndex(0)
  im.AlignTextToFramePadding()
  if disabled then dim(e.label) else im.TextUnformatted(e.label) end
  if e.tip then tooltip(e.tip .. (disabled and '\n\n(Needs the setting it depends on turned on.)' or '')) end
  im.TableSetColumnIndex(1)
  im.BeginDisabled(disabled)
  im.SetNextItemWidth(-1)
  local id = '##' .. e.k .. (e.bit or '')
  if e.kind == 'toggle' then
    local p = ptr(e.k, 'bool', v ~= 0)
    if im.Checkbox(id, p) then set(e.k, p[0] and 1 or 0) end
  elseif e.kind == 'bit' then
    local set_ = bit.band(v, e.bit) ~= 0
    local p = ptr(e.k .. e.bit, 'bool', e.invert ~= set_)
    if im.Checkbox(id, p) then
      local want = e.invert ~= p[0]
      set(e.k, want and bit.bor(v, e.bit) or bit.band(v, bit.bnot(e.bit)))
    end
  elseif e.kind == 'choice' then
    local cur = tostring(v)
    for _, o in ipairs(e.options) do if o[1] == v then cur = o[2] end end
    if im.BeginCombo(id, cur) then
      for _, o in ipairs(e.options) do
        if im.Selectable1(o[2] .. (o[1] == baseValue(e.k, e.def) and '  (default)' or '') .. '##' .. o[1], o[1] == v) then set(e.k, o[1]) end
      end
      im.EndCombo()
    end
  elseif e.kind == 'slider' then
    if e.cev then
      local p = ptr(e.k, 'float', v / 100)
      if im.SliderFloat(id, p, e.lo / 100, e.hi / 100, '+%.2f EV') then set(e.k, p[0] * 100) end
    else
      local p = ptr(e.k, 'int', v)
      if im.SliderInt(id, p, e.lo, e.hi, e.fmt) then set(e.k, p[0]) end
    end
  end
  im.EndDisabled()
  im.TableSetColumnIndex(2)
  if src == 'menu' then
    if im.SmallButton('Reset' .. id) then reset(e.k) end
    tooltip('Back to ' .. (parse(cfg.conf[e.k]) ~= nil and ('the value in z12rays.conf (' .. cfg.conf[e.k] .. ')') or ('the default (' .. tostring(baseValue(e.k, e.def)) .. ')')))
  elseif src == 'z12rays.conf' then
    dim('z12rays.conf')
    tooltip('Set in z12rays.conf. A change here overrides it.')
  end
end

local function settingsTable(entries)
  if im.BeginTable('##t' .. entries[1].k, 3, im.TableFlags_SizingStretchProp) then
    im.TableSetupColumn('label', im.TableColumnFlags_WidthStretch, 0.46)
    im.TableSetupColumn('value', im.TableColumnFlags_WidthStretch, 0.42)
    im.TableSetupColumn('reset', im.TableColumnFlags_WidthFixed, px(56))
    for _, e in ipairs(entries) do settingRow(e) end
    im.EndTable()
  end
end

-- the switch (z12rays_rt_mode.txt: "1" Z12 Rays's ray tracing, "0" the game's screen-space effects) -----------------------------

local function ssrOn()
  local function onv(key, off) local v = settings.getValue(key); return v ~= false and v ~= 'false' and v ~= off end
  return onv('PostFXSSREnabled') and onv('PostFXSSRQuality', 'Off')
end

local function setRT(want)
  rtOn[0] = want
  rtHold = 1.5
  writeFile('z12rays_rt_mode.txt', want and '1' or '0')
  if ui_message then ui_message(want and 'Z12 Rays: ray tracing ON' or 'Z12 Rays: ray tracing OFF (the game\'s screen-space effects)', 2, 'z12raysrt') end
end

-- tabs ------------------------------------------------------------------------------------------------------------------

local function tabFlags(name)
  if wantTab == name then wantTab = nil; return im.TabItemFlags_SetSelected end
  return 0
end

local function costBar(label, ms, frame, tip)
  im.TableNextRow()
  im.TableSetColumnIndex(0)
  im.TextUnformatted(label)
  if tip then tooltip(tip) end
  im.TableSetColumnIndex(1)
  local frac = frame > 0 and math.min(ms / frame, 1) or 0
  im.PushStyleColor2(im.Col_PlotHistogram, accent)
  im.ProgressBar(frac, im.ImVec2(-1, 0), string.format('%.2f ms', ms))
  im.PopStyleColor(1)
end

local function overviewTab()
  local running = live and liveAge < 2
  -- status and the switch
  local okA, adapter = pcall(function() return Engine.Render.getAdapterType() end)
  if okA and type(adapter) == 'string' and adapter ~= 'Vulkan' then
    colored(red, 'The game runs on ' .. adapter .. ': ray tracing needs its Vulkan renderer. Start the game with "Launch (Vulkan renderer)" in its launcher, or add -gfx vk to its Steam launch options.')
  elseif not running then
    colored(amber, live and string.format('No status from the ray tracing for %.0f s (the game paused, or it is not running).', liveAge)
      or 'Waiting for the ray tracing to report (it starts once a level is loaded).')
  elseif rtOn[0] then
    colored(green, 'Ray tracing is on')
  else
    colored(amber, 'Ray tracing is off: the game\'s own screen-space effects')
  end
  if not ssrOn() then
    colored(red, 'Paused: ray tracing needs Screen-space reflections on (Options > Graphics; the quality presets switch them off).')
  end
  if im.Checkbox('Ray tracing (Ctrl+Alt+R)##z12raysrt', rtOn) then setRT(rtOn[0]) end
  tooltip('Switches between Z12 Rays\'s ray tracing and the game\'s screen-space effects for this session, live: compare the two at the same moment.')

  -- what it costs here
  im.SeparatorText('What it costs on this machine')
  if running and live.frame_ms and live.frame_ms > 0 then
    im.TextUnformatted(string.format('Frame: %.1f ms (%.0f fps)', live.frame_ms, 1000 / live.frame_ms))
    if (live.static_tris or 0) > 0 then im.SameLine(); dim(string.format('   world: %.1f M triangles', live.static_tris / 1e6)) end
    local gpu = live.gpu or {}
    if rtOn[0] and im.BeginTable('##cost', 2, im.TableFlags_SizingStretchProp) then
      im.TableSetupColumn('part', im.TableColumnFlags_WidthStretch, 0.46)
      im.TableSetupColumn('bar', im.TableColumnFlags_WidthStretch, 0.54)
      local f = live.frame_ms
      costBar('Ambient occlusion, sky, bounce light', gpu.ao or 0, f, 'The Lighting tab: ambient occlusion, long-range sky visibility and bounce light.')
      costBar('Reflections', gpu.reflect or 0, f, 'Ray-traced reflections on glossy surfaces (the Reflections tab).')
      costBar('Sun shadows', gpu.sun or 0, f)
      costBar('Lamps and their shadows', gpu.shade or 0, f, 'Local lights with their ray-traced shadows, and the bounce light\'s final shading.')
      costBar('Moving objects (cars)', (gpu.decode or 0) + (gpu.blas or 0) + (gpu.tlas or 0), f, 'Cars and other moving objects rebuilt into the ray-traced scene every frame.')
      im.EndTable()
      dim('Not counted: glass, car mirrors and shadows on glass (they run inside the game\'s own shaders).')
    elseif not rtOn[0] then
      dim('Switch ray tracing on to see what its parts cost.')
    end
  else
    dim('Shown once the ray tracing reports.')
  end

  -- presets
  im.SeparatorText('Quality')
  local act = activePreset()
  local w = (im.GetContentRegionAvail().x - 3 * px(8)) / 4
  for i, p in ipairs(presets) do
    if i > 1 then im.SameLine() end
    local isAct = act == p
    if isAct then im.PushStyleColor2(im.Col_Button, accent); im.PushStyleColor2(im.Col_ButtonHovered, accent) end
    if im.Button(p.name .. (p.name == 'Ultra' and ' (default)' or '') .. '##preset', im.ImVec2(w, 0)) then applyPreset(p) end
    if isAct then im.PopStyleColor(2) end
    tooltip(p.desc)
  end
  im.TextWrapped(act and (act.name .. ': ' .. act.desc):gsub('%%', '%%%%') or 'Custom: the settings differ from every preset.')

  -- settings file
  im.SeparatorText('Settings')
  local n = 0
  for _ in pairs(menu) do n = n + 1 end
  im.TextWrapped(n == 0 and 'Everything as tuned (and as z12rays.conf sets it). Changes here apply within a second and are kept for the next game.'
    or string.format('%d setting%s changed here, kept in this game\'s user folder (z12rays_settings.txt) over z12rays.conf.', n, n == 1 and '' or 's'))
  im.BeginDisabled(n == 0)
  if im.Button('Reset everything##resetall') then menu = {}; dirty = true end
  im.EndDisabled()
  tooltip('Every setting back to its default (or what z12rays.conf sets).')
  im.SameLine()
  im.TextUnformatted('   Text size')
  im.SameLine()
  im.SetNextItemWidth(px(110))
  if im.BeginCombo('##menuscale', menuScale .. ' %') then
    for _, s in ipairs({ 100, 125, 150, 200, 250 }) do
      if im.Selectable1(s .. ' %##ms' .. s, s == menuScale) then menuScale = s; dirty = true end
    end
    im.EndCombo()
  end
  tooltip('The size of this menu\'s text (on a 4K screen 150-200 % reads like 100 % at 1080p).')
  if not cfgSeen then dim('(The ray tracing has not reported its settings yet: defaults shown are the menu\'s own.)') end
  im.Spacing()
  dim('Ctrl+Alt+J: this menu.  Ctrl+Alt+R: ray tracing on/off.  Both can be changed in Options > Controls.')
end

local function topicTab(t)
  for _, s in ipairs(t.sections) do
    im.SeparatorText(s[1])
    settingsTable(s[2])
  end
end

local function allTab()
  im.TextWrapped('Every setting the ray tracing reads, with its default. Values are whole numbers (0 off, 1 on for switches); Enter applies one. Most are for testing: the topic tabs hold the ones worth changing.')
  im.SetNextItemWidth(-1)
  im.InputTextWithHint('##z12raysfilter', 'Filter (e.g. glass, gi, shadow)', filter, 64)
  local f = ffi.string(filter):lower()
  local keys, seen = {}, {}
  local function add(k) if not seen[k] and k:sub(1, 3) == 'rt_' then seen[k] = true; keys[#keys + 1] = k end end
  for k in pairs(cfg.defaults) do add(k) end   -- (the keys the module reads; z12rays.conf's others are the layer's, read at start)
  for k in pairs(menu) do add(k) end
  table.sort(keys)
  if #keys == 0 then dim('The ray tracing has not reported its settings yet.'); return end
  if im.BeginTable('##all', 4, bit.bor(im.TableFlags_RowBg, im.TableFlags_BordersInnerH, im.TableFlags_SizingStretchProp, im.TableFlags_ScrollY), im.ImVec2(0, -1)) then
    im.SetWindowFontScale(scale)   -- (a scrolling table is a window of its own)
    im.TableSetupColumn('Setting', im.TableColumnFlags_WidthStretch, 0.5)
    im.TableSetupColumn('Value', im.TableColumnFlags_WidthStretch, 0.25)
    im.TableSetupColumn('Default', im.TableColumnFlags_WidthStretch, 0.13)
    im.TableSetupColumn('##reset', im.TableColumnFlags_WidthFixed, px(56))
    im.TableHeadersRow()
    for _, k in ipairs(keys) do
      local e = byKey[k]
      if f == '' or k:find(f, 1, true) or (e and e.label:lower():find(f, 1, true)) then
        local v, src = value(k, e and e.def)
        im.TableNextRow()
        im.TableSetColumnIndex(0)
        im.AlignTextToFramePadding()
        im.TextUnformatted(k)
        if e then tooltip(e.label .. ': ' .. e.tip) end
        im.TableSetColumnIndex(1)
        im.SetNextItemWidth(-1)
        local p = ptr(k, 'int', v)
        if im.InputInt('##all' .. k, p, 0, 0, im.InputTextFlags_EnterReturnsTrue) then set(k, p[0]) end
        im.TableSetColumnIndex(2)
        im.AlignTextToFramePadding()
        dim(cfg.defaults[k] ~= nil and tostring(cfg.defaults[k]) or '-')
        im.TableSetColumnIndex(3)
        if src == 'menu' then
          if im.SmallButton('Reset##all' .. k) then reset(k) end
        elseif src == 'z12rays.conf' then
          dim('z12rays.conf')
        end
      end
    end
    im.EndTable()
  end
end

-- debug views (kernel debug bits): what each shows
local views = {
  { 'Normal', 0 },
  { 'Traced mirrors (magenta) and glass (cyan)', 8388608 },
  { 'Mirror hits: vehicle red, terrain green, world blue', 67108864 },
  { 'Grey world (every albedo 0.5)', 4 },
  { 'No normal maps', 2 },
  { 'Bounce light alone (x8)', 128 },
  { 'Long-range sky visibility alone', 16384 },
  { 'No ambient light', 32768 },
  { 'Local-light shadow rays per pixel', 8192 },
  { 'Geometric normals', 1 },
  { 'The traced scene from the camera (its colours, road decals blended)', 64 },
}

local function debugTab()
  if not live then
    dim('No status from the ray tracing yet (z12rays_live.json).')
  else
    if liveAge > 2 then colored(red, string.format('status %.0f s old (the game paused or the ray tracing not running)', liveAge)) end
    im.TextUnformatted(string.format('frame %d   exposure %.4g   sky SH %.3g', live.frame or 0, live.exposure or 0, live.sky_sh_dc or 0))
    im.SeparatorText('Sun shadows')
    local traced, blocked = live.sun_traced or 0, live.sun_blocked or 0
    im.TextUnformatted(string.format('%d px traced, %.1f%% blocked', traced, traced > 0 and 100 * blocked / traced or 0))
    local bad = (live.px_vehicle_tri_gt24m or 0) + (live.px_tri_gt300m or 0)
    colored(bad > 0 and red or green, string.format('%d px behind impossible vehicle triangles, %d px behind sky-sized ones',
      live.px_vehicle_tri_gt24m or 0, live.px_tri_gt300m or 0))
    im.TextUnformatted(string.format('longest blocker: vehicle %.1f m (at %.1f m), world %.1f m (at %.1f m)',
      live.longest_vehicle_blocker_m or -1, live.vehicle_blocker_t or 0, live.longest_world_blocker_m or -1, live.world_blocker_t or 0))
    im.SeparatorText('Scene')
    im.TextUnformatted(string.format('%d dynamic triangles in %d jobs', live.dyn_tris or 0, live.dyn_jobs or 0))
    im.TextUnformatted(string.format('Textures: version %d, bindless set moves %d', live.tex_version or 0, live.bindless_moves or 0))
    im.TextUnformatted(string.format('Black box: %d frames kept', live.rows or 0))
    if live.last_dump and live.last_dump ~= '' then dim('last dump: ' .. live.last_dump) end
  end
  im.SeparatorText('Logging')
  settingsTable({
    toggle('rt_status_log', 'Status lines in the log', 'The ray tracing\'s status every 5 s in the game\'s log (for bug reports).', 0),
    toggle('rt_fps', 'Frame rate in the log', 'Frames per second and frame-time percentiles every 5 s in the game\'s log.', 0),
  })
  im.SeparatorText('Debug view')
  for _, v in ipairs(views) do
    if im.RadioButton2(v[1] .. '##z12raysview', view, v[2]) then writeFile('z12rays_debug_view.txt', tostring(view[0])) end
  end
  im.SeparatorText('Black box')
  im.TextUnformatted('What do you see? (saved with the dump)')
  im.SetNextItemWidth(-1)
  im.InputText('##z12raysnote', note, 256)
  if im.Button('Dump the black box (last 20 s)') then
    writeFile('z12rays_debug_request.txt', ffi.string(note))
    requested = 3
  end
  if requested > 0 then im.SameLine(); im.TextColored(green, 'requested') end
end

-- frame -----------------------------------------------------------------------------------------------------------------

local function onUpdate(dtReal)
  poll = poll + dtReal
  cfgPoll = cfgPoll + dtReal
  liveAge = liveAge + dtReal
  sinceSave = sinceSave + dtReal
  if requested > 0 then requested = requested - dtReal end
  if rtHold > 0 then rtHold = rtHold - dtReal end
  if poll >= 0.25 then poll = 0; readLive() end
  if cfgPoll >= 1 then cfgPoll = 0; readConfig() end
  beat = beat + dtReal
  if beat >= 2 then   -- (the module publishes its status and settings while this file is newer than its own start: kept fresh,
    beat = 0          -- so a menu loaded before the module, or a module reloaded since, still gets them)
    writeFile('z12rays_debug_view.txt', tostring(view[0]))
  end
  if dirty and sinceSave >= 0 and (sinceSave >= 0.2 or not im.IsAnyItemActive()) then save() end
  if not open[0] then return end
  scale = menuScale / 100
  local cond = im.Cond_FirstUseEver
  if sizedScale ~= nil and sizedScale ~= menuScale then cond = im.Cond_Always              -- (a new text size: the window to match)
  elseif sizedScale == nil and menuScale ~= 100 then cond = im.Cond_Once end               -- (a larger size kept from an earlier game)
  im.SetNextWindowSize(im.ImVec2(px(660), px(720)), cond)
  sizedScale = menuScale
  if im.Begin('Z12 Rays ray tracing', open) then
    im.SetWindowFontScale(scale)
    im.PushStyleColor2(im.Col_TextDisabled, grey)   -- (the game's theme draws hints and disabled text red)
    if im.BeginTabBar('##z12raystabs') then
      if im.BeginTabItem('Overview', nil, tabFlags('Overview')) then overviewTab(); im.EndTabItem() end
      for _, t in ipairs(tabs) do
        if im.BeginTabItem(t.name, nil, tabFlags(t.name)) then topicTab(t); im.EndTabItem() end
      end
      if im.BeginTabItem('All settings', nil, tabFlags('All settings')) then allTab(); im.EndTabItem() end
      if im.BeginTabItem('Debug', nil, tabFlags('Debug')) then debugTab(); im.EndTabItem() end
      im.EndTabBar()
    end
    im.PopStyleColor(1)
  end
  im.End()
end

local function onExtensionLoaded()
  load()
  readConfig()
  rtOn[0] = readFile('z12rays_rt_mode.txt') ~= '0'   -- (the switch's file: the guard sets it at game start)
  writeFile('z12rays_debug_view.txt', '0')   -- (the module publishes its status and settings while this file is from this game)
end

local function show(tab)
  open[0] = true
  wantTab = tab
  writeFile('z12rays_menu_seen.txt', '1')   -- (the guard's hint at level load stops once the menu has been opened)
end

M.toggle = function() if open[0] then open[0] = false else show(nil) end end
M.open = show
M.toggleRT = function() setRT(readFile('z12rays_rt_mode.txt') == '0') end   -- (the "Z12 Rays: ray tracing on/off" input action, Ctrl+Alt+R by default: from the switch's file, not the box, right after a level load too)
M.setRT = setRT
M.onUpdate = onUpdate
M.onExtensionLoaded = onExtensionLoaded
return M
