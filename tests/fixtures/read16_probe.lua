-- read16_probe.lua - Minimal read-only 16x uint32 probe for apple-to-apple
-- head-to-head comparison against Frida 16.7.19 on dummy_game_tick.
local MODULE = "dummy_game.exe"
local SIGNATURE = "56 53 50 2D 44 55 4D 4D 59 2D 41 4E 43 48 A5 5A"
local anchor = assert(vespera.memory.scan_pattern(MODULE, SIGNATURE))

local addrs = {}
for i = 1, 16 do
    addrs[i] = anchor + (i - 1) * 64
end

local sink = 0
vespera.on_tick(function()
    local acc = 0
    for i = 1, 16 do
        local v = vespera.memory.read_u32(addrs[i])
        if v then acc = acc + v end
    end
    sink = acc
end)

vespera.log.info(string.format("read16_probe.lua attached: anchor=0x%x (16 safe u32 reads/tick)", anchor))
