-- run by BeamNG when the mod loads: Z12 Rays's guard, kept loaded for the whole session (see z12raysguard.lua)
setExtensionUnloadMode('z12raysguard', 'manual')
setExtensionUnloadMode('z12raysmenu', 'manual')   -- (once loaded, the menu stays through level loads: its window, debug view and switch state)
extensions.load('z12raysguard')
