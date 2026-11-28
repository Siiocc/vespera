-- dummy_coop.lua - Lua co-op adapter for examples/dummy_game (M4).
-- Equivalent to dummy_coop.dll: signature scan + 3-level pointer chains,
-- MemoryWatcher-driven state publishing with a 15-frame keep-alive, remote
-- slot writes, and SceneTransitionBarrier scene sync. Everything registered
-- here is removed by LuaScriptHost when the script is unloaded.

local MODULE = "dummy_game.exe"
local SIGNATURE = "56 53 50 2D 44 55 4D 4D 59 2D 41 4E 43 48 A5 5A"
local ANCHOR_WORLD, WORLD_SCENE, SCENE_SLOTS = 0x10, 0x18, 0x10
local SLOTS_LOCAL, SLOTS_REMOTE, PLAYER_SCENE = 0x08, 0x1C, 0x0C
local KEEPALIVE_FRAMES = 15
local STATE = "<fffI4I4" -- PlayerState { float x, y, z; uint32 scene_id; uint32 seq }
local KEY = vespera.sync.hash_key("dummy.player_state")

local anchor = assert(vespera.memory.scan_pattern(MODULE, SIGNATURE))
local base = anchor + ANCHOR_WORLD
local local_chain = vespera.pointer_chain.absolute(base, { WORLD_SCENE, SCENE_SLOTS, SLOTS_LOCAL })
local remote_chain = vespera.pointer_chain.absolute(base, { WORLD_SCENE, SCENE_SLOTS, SLOTS_REMOTE })
assert(local_chain:resolve())

local frames, pending_scene, current_scene = 0, nil, 0

local function read_local()
    local addr = local_chain:resolve()
    if not addr then return nil end
    local x, y, z = vespera.memory.read_f32(addr), vespera.memory.read_f32(addr + 4), vespera.memory.read_f32(addr + 8)
    local scene, seq = vespera.memory.read_u32(addr + 12), vespera.memory.read_u32(addr + 16)
    if not (x and y and z and scene and seq) then return nil end
    return string.pack(STATE, x, y, z, scene, seq)
end

vespera.sync.register_property(KEY, function(_, _, bytes)
    if #bytes ~= 20 then return end
    local addr = remote_chain:resolve()
    if not addr then return end
    local x, y, z, scene, seq = string.unpack(STATE, bytes)
    vespera.memory.write_f32(addr, x)
    vespera.memory.write_f32(addr + 4, y)
    vespera.memory.write_f32(addr + 8, z)
    vespera.memory.write_u32(addr + 12, scene)
    vespera.memory.write_u32(addr + 16, seq)
end)

vespera.watch(local_chain, 20, function(_, old, new)
    vespera.sync.publish_bytes(KEY, new)
    local _, _, _, before = string.unpack(STATE, old)
    local _, _, _, now = string.unpack(STATE, new)
    if now == before then return end
    local in_progress = vespera.sync.scene_state() ~= "InWorld" and pending_scene == now
    if in_progress or current_scene == now then return end -- caused by the barrier itself
    local ok, err = vespera.sync.begin_scene_transition(now)
    if ok then
        vespera.log.info(string.format("dummy_coop.lua: local scene %d -> %d, transition requested", before, now))
    else
        vespera.log.warn("dummy_coop.lua: begin_scene_transition failed: " .. tostring(err))
    end
end)

vespera.on_scene_change(function(kind, epoch, scene)
    if kind ~= "begin" then
        if kind == "committed" then current_scene = scene end
        pending_scene = nil
        vespera.log.info(string.format("dummy_coop.lua: scene %d epoch %d %s", scene, epoch, kind))
        return
    end
    pending_scene = scene
    local addr = local_chain:resolve()
    if addr and vespera.memory.read_u32(addr + PLAYER_SCENE) ~= scene then
        vespera.memory.write_u32(addr + PLAYER_SCENE, scene)
    end
    vespera.sync.mark_scene_loaded(scene)
    vespera.log.info(string.format("dummy_coop.lua: scene begin epoch %d -> scene %d, marked loaded", epoch, scene))
end)

vespera.on_tick(function()
    frames = frames + 1
    if frames % KEEPALIVE_FRAMES ~= 0 then return end
    local state = read_local()
    if state then vespera.sync.publish_bytes(KEY, state) end
end)

vespera.log.info(string.format("dummy_coop.lua attached: anchor 0x%x", anchor))
