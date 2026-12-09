-- The script catches the error and runs on: it ends all the same.
local caught = 0
local t = {}
while true do
  local ok = pcall(function()
    for i = 1, 200000 do t[#t + 1] = string.rep("a", 40) .. i end
  end)
  if not ok then caught = caught + 1 end
end
