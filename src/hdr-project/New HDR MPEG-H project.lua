-- New 4K HDR project: Rec.2020 PQ, 59.94p, one timeline whose track and bus are
-- MPEG-H 5.1+4H.  The scripting API cannot set a bus format, so the timeline comes
-- from the .drt beside this file.
local resolve = resolve or Resolve()
local pm = resolve:GetProjectManager()
local here = debug.getinfo(1, "S").source:match("^@?(.*)%.lua$")

local current = pm:GetCurrentProject()
if current and current:GetName() ~= "Untitled Project" then pm:SaveProject() end

local project, name
for i = 1, 99 do
    name = "HDR MPEG-H" .. (i > 1 and " " .. i or "")
    project = pm:CreateProject(name)
    if project then break end
end
if not project then print("could not create the project") return end

-- In this order: the preset resets the ones after it.
local settings = {
    { "colorScienceMode", "davinciYRGBColorManagedv2" },
    { "isAutoColorManage", "0" },
    { "rcmPresetMode", "HDR Rec.2020 PQ" },
    { "separateColorSpaceAndGamma", "1" },
    { "colorSpaceInput", "Rec.709" },
    { "colorSpaceInputGamma", "Rec.709" },
    { "colorSpaceTimeline", "Rec.2020" },
    { "colorSpaceTimelineGamma", "Rec.2100 ST2084" },
    { "colorSpaceOutput", "Rec.2020" },
    { "colorSpaceOutputGamma", "Rec.2100 ST2084" },
    { "timelineWorkingLuminanceMode", "HDR 1000" },
    { "inputDRT", "DaVinci" },
    { "outputDRT", "DaVinci" },
    { "useInverseDRT", "1" },
    { "useColorSpaceAwareGradingTools", "1" },
    { "imageResizingGamma", "Log" },
    { "graphicsWhiteLevel", "200" },
    { "hdrMasteringOn", "1" },
    { "hdrMasteringLuminanceMax", "1000" },
    { "hdr10PlusControlsOn", "1" },
    { "timelineResolutionWidth", "3840" },
    { "timelineResolutionHeight", "2160" },
    { "timelineFrameRate", "59.94" },
    { "timelinePlaybackFrameRate", "59.94" },
    { "videoMonitorFormat", "UHD 2160p 59.94" },
    { "videoMonitorBitDepth", "10" },
}
for _, s in ipairs(settings) do
    if tostring(project:GetSetting(s[1])) ~= s[2] and not project:SetSetting(s[1], s[2]) then
        print("not accepted: " .. s[1] .. " = " .. s[2])
    end
end

local timeline = project:GetMediaPool():ImportTimelineFromFile(here .. ".drt",
    { importSourceClips = false })
if timeline then
    timeline:SetName("Timeline 1")
    project:SetCurrentTimeline(timeline)
    timeline:SetSetting("useCustomSettings", "0")      -- follow the project settings
else print("could not import " .. here .. ".drt") end
pm:SaveProject()

-- CIE scope: Rec.709 drawn over the timeline's Rec.2020.  It is part of the UI
-- layout, so change that one value in a copy of the current layout and load it.
local function hex(s) return (s:gsub(".", function(c) return ("00%02x"):format(c:byte()) end)) end
local tmp, preset = os.tmpname(), "rlp-cie-scope"
if resolve:SaveLayoutPreset(preset) and resolve:ExportLayoutPreset(preset, tmp) then
    local f = io.open(tmp, "rb"); local layout = f:read("*a"); f:close()
    local key = hex("ScopeShow2ndGamut") .. "0000000200"      -- QVariant int; -1 none, 0 Rec.709
    local changed, n = layout:gsub(key .. "%x%x%x%x%x%x%x%x", key .. "00000000")
    resolve:DeleteLayoutPreset(preset)
    if n > 0 and changed ~= layout then
        f = io.open(tmp, "wb"); f:write(changed); f:close()
        if resolve:ImportLayoutPreset(tmp, preset) then
            resolve:LoadLayoutPreset(preset)
            resolve:DeleteLayoutPreset(preset)
        end
    end
end
os.remove(tmp)
print("created " .. name)
