local s = v5.get_state()
v5.log("in=" .. s.token .. "," .. s.n)
s.token = "x"
v5.log("again=" .. v5.get_state().token)
v5.set_state({ token = "t2" })
v5.log("out=" .. v5.get_state().token)
local t = { deep = { 1, 2 } }
v5.set_state(t)
t.deep[1] = 99
v5.log("kept=" .. v5.get_state().deep[1])
