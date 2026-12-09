-- The surface: _G's names, exactly, and what the script can reach.
local names = {}
for name in pairs(_G) do names[#names + 1] = name end
table.sort(names)
v5.log(table.concat(names, " "))
v5.log("load=" .. type(load) .. " warn=" .. type(warn) .. " pack=" .. type(string.pack))
local gone = { "dump", "io", "os", "package", "debug", "require", "dofile", "loadfile", "print" }
local words = {}
for i, name in ipairs(gone) do
  words[i] = name .. "=" .. tostring(name == "dump" and string.dump or _G[name])
end
v5.log(table.concat(words, " "))
