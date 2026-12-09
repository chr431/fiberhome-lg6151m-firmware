v5.log(v5.code.base64("hello, world"))
v5.log(v5.code.unbase64("aGVsbG8sIHdvcmxk"))
v5.log(v5.code.unbase64("aGVsbG8sIHdvcmxk\n"))
v5.log(v5.code.unbase64("__8") == "\255\255" and "url" or "no")
v5.log(v5.code.base64("\255\255") .. v5.code.base64("a") .. v5.code.base64("ab"))
v5.log(v5.code.hex("\1\2\255"))
v5.log(v5.code.hex(v5.code.unhex("0102FF")))
v5.log(v5.code.url_encode("a b&c=/~"))
v5.log(v5.code.url_decode("a%20b%26c%3D%2F~") .. "|" .. v5.code.url_decode("a+b"))
v5.log(v5.code.json({ 1, "a", true }) .. v5.code.json({}))
local back = v5.code.unjson('{"a":[1,2,{"b":null}],"c":"t"}')
v5.log("back=" .. back.a[1] .. "," .. back.a[2] + 1 .. "," .. tostring(back.a[3].b) .. "," .. back.c)
v5.log("float=" .. v5.code.unjson("1.5") + 0 .. " int=" .. math.type(v5.code.unjson("2")))
for _, pair in ipairs({ { "unbase64", "a*" }, { "unhex", "abc" }, { "url_decode", "a%zz" },
                        { "unjson", "{" } }) do
  local ok, why = pcall(v5.code[pair[1]], pair[2])
  v5.log(pair[1] .. "=" .. tostring(ok) .. " " .. tostring(why))
end
