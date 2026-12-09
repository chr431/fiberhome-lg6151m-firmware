v5.eap.send("\1\1\0\4\1")
v5.log("recv=" .. v5.code.hex(v5.eap.recv(1000)))
v5.log("none=" .. tostring(v5.eap.recv(0)))
