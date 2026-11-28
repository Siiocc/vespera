-- godot4_coop.lua - co-op adapter for an UNMODIFIED Godot_v4.3-stable_win64.exe
-- (M5). Uses the ASLR-invariant 5-level Node3D pointer chains that Paper 1
-- (mem-pointer-lab) recovered for the Player node of the benchmark project:
--   "Godot_v4.3-stable_win64.exe"+0x7E38260 -> [0x3F0, 0x98, 0x58, 0x10, +X]
--   X = 0x424  Node3D global_transform.origin  (float x, y, z)
--   X = 0x454  Node3D local_transform.origin   (float x, y, z)
-- Host (VESPERA_IS_HOST == 1): watches local_transform.origin and broadcasts
--   {x, y, z, seq, host_time_us} on every change (+ keep-alive every 30 frames).
-- Client: writes the received origin into its own local_transform and
--   global_transform origins, reads both back and logs the exact values.

local MODULE, BASE = "Godot_v4.3-stable_win64.exe", 0x7E38260
local PREFIX = { 0x3F0, 0x98, 0x58, 0x10 }
local GLOBAL_ORIGIN, LOCAL_ORIGIN = 0x424, 0x454
local KEY = vespera.sync.hash_key("godot4.player_origin")
local WIRE = "<fffI4i8" -- x, y, z, seq, host_time_us
local KEEPALIVE_FRAMES = 30
local is_host = VESPERA_IS_HOST == 1

local function chain(last)
    local offsets = { table.unpack(PREFIX) }
    offsets[#offsets + 1] = last
    return vespera.pointer_chain.module(MODULE, BASE, offsets)
end
local global_chain, local_chain = chain(GLOBAL_ORIGIN), chain(LOCAL_ORIGIN)

local function read_vec3(c)
    local addr = c:resolve()
    if not addr then return nil end
    local x, y, z = vespera.memory.read_f32(addr), vespera.memory.read_f32(addr + 4), vespera.memory.read_f32(addr + 8)
    if not (x and y and z) then return nil end
    return x, y, z
end

local function write_vec3(c, x, y, z)
    local addr = c:resolve()
    if not addr then return false end
    return vespera.memory.write_f32(addr, x) and vespera.memory.write_f32(addr + 4, y)
        and vespera.memory.write_f32(addr + 8, z) or false
end

local seq, frames, last_seq, resolved = 0, 0, -1, false
local function check_resolved()
    if resolved then return true end
    local x, y, z = read_vec3(local_chain)
    if not x then return false end
    resolved = true
    vespera.log.info(string.format("godot4_coop player chain resolved: local origin (%.4f, %.4f, %.4f)", x, y, z))
    return true
end

if is_host then
    vespera.watch(local_chain, 12, function(_, _, new)
        local x, y, z = string.unpack("<fff", new)
        seq = seq + 1
        local now = vespera.time_us()
        vespera.sync.publish_bytes(KEY, string.pack(WIRE, x, y, z, seq, now), true)
        vespera.log.info(string.format("godot4_coop host published seq=%d x=%.4f y=%.4f z=%.4f t_us=%d", seq, x, y, z, now))
    end)
    vespera.on_tick(function()
        frames = frames + 1
        if not check_resolved() or frames % KEEPALIVE_FRAMES ~= 0 then return end
        local x, y, z = read_vec3(local_chain)
        if x then vespera.sync.publish_bytes(KEY, string.pack(WIRE, x, y, z, seq, vespera.time_us())) end
    end)
else
    vespera.sync.register_property(KEY, function(_, _, bytes)
        if #bytes ~= string.packsize(WIRE) then return end
        local x, y, z, s, host_t = string.unpack(WIRE, bytes)
        local ok_l, ok_g = write_vec3(local_chain, x, y, z), write_vec3(global_chain, x, y, z)
        if s == last_seq then return end
        last_seq = s
        local lx, ly, lz = read_vec3(local_chain)
        local gx, gy, gz = read_vec3(global_chain)
        local now = vespera.time_us()
        vespera.log.info(string.format(
            "godot4_coop client applied seq=%d target=(%.4f,%.4f,%.4f) local=(%.4f,%.4f,%.4f) global=(%.4f,%.4f,%.4f) "
            .. "write_ok=%s/%s t_us=%d latency_us=%d", s, x, y, z, lx or 0 / 0, ly or 0 / 0, lz or 0 / 0,
            gx or 0 / 0, gy or 0 / 0, gz or 0 / 0, tostring(ok_l), tostring(ok_g), now, now - host_t))
    end)
    vespera.on_tick(check_resolved)
end

-- The Player node may not exist yet (scene still loading): chains are
-- re-resolved every frame and the watch skips frames that do not resolve.
check_resolved()
vespera.log.info("godot4_coop.lua attached as " .. (is_host and "host" or "client"))
