-- (the earlier status panel's name, kept for its console commands: the panel is the Debug tab of Z12 Rays's menu, z12raysmenu.lua)
-- Console: extensions.load('z12raysdebug') then z12raysdebug.toggle()
local M = {}
extensions.load('z12raysmenu')
M.toggle = function() if z12raysmenu then z12raysmenu.open('Debug') end end
M.toggleRT = function() if z12raysmenu then z12raysmenu.toggleRT() end end
M.setRT = function(on) if z12raysmenu then z12raysmenu.setRT(on) end end
return M
