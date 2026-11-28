-- Vespera sample Lua adapter (M3 fixture).
-- The host defines CHAIN_BASE and OFF1..OFF4 (define_constant) for a
-- 4-offset pointer chain whose target is an int32 "health" value.

local chain = vespera.pointer_chain.absolute(CHAIN_BASE, { OFF1, OFF2, OFF3, OFF4 })

local KEY_HEALTH = vespera.sync.hash_key("player.health")
local KEY_REMOTE = vespera.sync.hash_key("remote.health")

ticks = 0
health = 0
health_changes = 0
last_watched = 0
remote_value = 0
remote_updates = 0
scene_begins = 0
scene_commits = 0
scene_aborts = 0
resolved_addr = 0

vespera.sync.register_property(KEY_REMOTE, function(from, key, bytes)
    remote_value = string.unpack("<i4", bytes)
    remote_updates = remote_updates + 1
end)

vespera.watch(chain, 4, function(id, old, new)
    health_changes = health_changes + 1
    last_watched = string.unpack("<i4", new)
end)

vespera.on_tick(function(frame, dt)
    local addr, err = chain:resolve()
    if not addr then
        vespera.log.warn("chain unresolved: " .. tostring(err))
        return
    end
    resolved_addr = addr
    health = vespera.memory.read_i32(addr)
    vespera.watch.poll()
    vespera.sync.publish_u32(KEY_HEALTH, health)
    ticks = ticks + 1
end)

vespera.on_scene_change(function(kind, epoch, scene)
    if kind == "begin" then
        scene_begins = scene_begins + 1
        -- This "game" loads instantly.
        vespera.sync.mark_scene_loaded(scene)
    elseif kind == "committed" then
        scene_commits = scene_commits + 1
    else
        scene_aborts = scene_aborts + 1
    end
end)

-- Heals the player through Lua: used by the test to check write_i32.
function heal(amount)
    local addr = chain:resolve()
    return vespera.memory.write_i32(addr, vespera.memory.read_i32(addr) + amount)
end

vespera.log.info("sample_adapter.lua loaded")
