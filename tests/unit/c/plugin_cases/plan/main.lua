-- A run that ends with a plan, after the probe the design's script makes.
local probe = v5.http.get("http://192.0.2.1/probe")
if probe.status == 204 then
  return v5.plan{ ttl_s = 600 }
end
return v5.fail("not up (HTTP " .. probe.status .. ")")
