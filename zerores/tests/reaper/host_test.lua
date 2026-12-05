-- REAPER host test for ZeroRes (run: reaper -nosplash -new host_test.lua)
-- env ZR_DIR    : folder with res.wav / impulse.wav, renders go to ZR_DIR/out
-- env ZR_FORMAT : plug-in name prefix as REAPER lists it, e.g. "VST3:ZeroRes"
local dir = os.getenv("ZR_DIR")
local fxname = os.getenv("ZR_FORMAT") or "VST3:ZeroRes"
local tag = (fxname:match("^(%w+):") or "x"):lower()
local logf = dir .. "/out/log_" .. tag .. ".txt"

local function log(s)
  local f = io.open(logf, "a"); f:write(s .. "\n"); f:close()
end

local function setParam(tr, fx, name, normalized)
  for i = 0, reaper.TrackFX_GetNumParams(tr, fx) - 1 do
    local _, pn = reaper.TrackFX_GetParamName(tr, fx, i, "")
    if pn == name then
      reaper.TrackFX_SetParamNormalized(tr, fx, i, normalized)
      return true
    end
  end
  log("missing param " .. name)
  return false
end

local function renderCase(name, wav, params)
  -- fresh project content
  while reaper.CountTracks(0) > 0 do reaper.DeleteTrack(reaper.GetTrack(0, 0)) end
  reaper.InsertTrackAtIndex(0, true)
  local tr = reaper.GetTrack(0, 0)
  reaper.SetOnlyTrackSelected(tr)
  reaper.SetEditCurPos(0, false, false)
  reaper.InsertMedia(dir .. "/" .. wav, 0)
  local fx = reaper.TrackFX_AddByName(tr, fxname, false, -1)
  if fx < 0 then log("FX NOT FOUND " .. fxname); return end
  for k, v in pairs(params) do setParam(tr, fx, k, v) end
  local _, pdc = reaper.TrackFX_GetNamedConfigParm(tr, fx, "pdc")
  log(string.format("case %s fx=%d params=%d pdc=%s", name, fx, reaper.TrackFX_GetNumParams(tr, fx), tostring(pdc)))
  reaper.GetSetProjectInfo_String(0, "RENDER_FILE", dir .. "/out", true)
  reaper.GetSetProjectInfo_String(0, "RENDER_PATTERN", tag .. "_" .. name, true)
  reaper.GetSetProjectInfo(0, "RENDER_SRATE", 48000, true)
  reaper.GetSetProjectInfo(0, "RENDER_CHANNELS", 2, true)
  reaper.GetSetProjectInfo(0, "RENDER_BOUNDSFLAG", 1, true)        -- entire project
  reaper.GetSetProjectInfo_String(0, "RENDER_FORMAT", "evaw", true) -- WAV
  reaper.Main_OnCommand(42230, 0)   -- render with most recent settings, auto-close
end

os.remove(logf)
-- pin the project rate: otherwise REAPER follows the audio device (e.g. 44.1 kHz)
-- and resamples the 48 kHz test files, which breaks the bit-exact null checks
reaper.GetSetProjectInfo(0, "PROJECT_SRATE", 48000, true)
reaper.GetSetProjectInfo(0, "PROJECT_SRATE_USE", 1, true)
log("start " .. fxname)
-- depth/detail are 0..10, maxCut 0..40 dB -> normalised 0..1
renderCase("null", "res.wav", {["Max Cut"] = 0.0})
renderCase("impulse", "impulse.wav", {["Max Cut"] = 0.0})
renderCase("d6", "res.wav", {["Depth"] = 0.6, ["Detail"] = 0.7})
renderCase("d9", "res.wav", {["Depth"] = 0.9, ["Detail"] = 0.7})
renderCase("d6ms", "res.wav", {["Depth"] = 0.6, ["Detail"] = 0.7, ["Mid/Side"] = 1.0})
renderCase("delta", "res.wav", {["Depth"] = 0.6, ["Detail"] = 0.7, ["Delta"] = 1.0})
log("done")
reaper.Main_SaveProjectEx(0, dir .. "/out/" .. tag .. "_session.rpp", 0)   -- avoid save prompt
reaper.Main_OnCommand(40004, 0)   -- quit
