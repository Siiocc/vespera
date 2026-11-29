-- ue5_dx11_probe.lua - minimal Lua equivalent of ue5_probe.dll's per-frame probe
-- for an unmodified UE5 (DX11) game. Read-only: no writes, no sync properties.
-- Each Present callback performs 16 reads of the main module (PE header and
-- the e_lfanew-selected NT header) and records the frame interval and the
-- probe cost; a summary is logged every 300 frames and on the first tick.
local base = assert(vespera.memory.module_base(""))
local lfanew = vespera.memory.read_u32(base + 0x3C) or 0
local probes = { base, base + 0x3C, base + lfanew, base + lfanew + 0x18 }
local frames, failures, probe_us, interval_ms, intervals = 0, 0, 0, 0, 0

vespera.log.info(string.format("ue5_dx11_probe lua attached: base=0x%X e_lfanew=0x%X", base, lfanew))

vespera.on_tick(function(frame_index, dt)
  local t0 = vespera.time_us()
  for i = 1, 16 do
    if vespera.memory.read_u64(probes[(i % #probes) + 1]) == nil then failures = failures + 1 end
  end
  probe_us = probe_us + (vespera.time_us() - t0)
  frames = frames + 1
  if frame_index > 0 and dt > 0 then intervals, interval_ms = intervals + 1, interval_ms + dt * 1000 end
  if frames == 1 or frames % 300 == 0 then
    local mspf = intervals > 0 and interval_ms / intervals or 0
    vespera.log.info(string.format("ue5_dx11_probe lua frames=%d mspf=%.3f fps=%.1f probe_mean_us=%.2f failures=%d",
      frames, mspf, mspf > 0 and 1000 / mspf or 0, probe_us / frames, failures))
  end
end)
