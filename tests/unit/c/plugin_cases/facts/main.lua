-- What the start record told the host, as the script sees it.
local link = v5.link()
v5.log("event=" .. v5.event .. " synced=" .. tostring(v5.clock_synced))
v5.log("link=" .. link.id .. "," .. link.kind .. "," .. link.device .. "," .. tostring(link.address) ..
       "," .. tostring(link.prefix) .. "," .. tostring(link.gateway) .. "," .. table.concat(link.dns, ";"))
v5.log("config=" .. v5.config.mode .. "," .. v5.config.ttl_s .. "," .. v5.config.name .. "," ..
       tostring(v5.config.on))
v5.log("types=" .. math.type(v5.config.ttl_s) .. "," .. math.type(v5.config.ratio) .. "," ..
       type(v5.config.on) .. "," .. tostring(v5.config.missing))
v5.log("now=" .. math.type(v5.now()) .. " " .. type(v5.get_state()))
