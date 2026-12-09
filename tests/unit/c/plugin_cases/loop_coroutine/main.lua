-- A coroutine has the hook too.
local co = coroutine.create(function() while true do end end)
coroutine.resume(co)
