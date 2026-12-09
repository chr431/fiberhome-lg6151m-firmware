-- The script catches the end and runs on: it ends all the same.
local caught = 0
while true do
  local ok = pcall(function() while true do end end)
  if not ok then caught = caught + 1 end
end
