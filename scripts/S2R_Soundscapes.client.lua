--!nonstrict
-- Source2ToRoblox soundscape player (client).
-- Mirrors Source soundscape behaviour: the active soundscape is the nearest soundscape zone that is within its
-- radius and visible from the camera. It stays active until another zone takes over.

local Players = game:GetService("Players")
local ReplicatedStorage = game:GetService("ReplicatedStorage")
local SoundService = game:GetService("SoundService")
local TweenService = game:GetService("TweenService")

local data = ReplicatedStorage:WaitForChild("S2R_Soundscapes", 60)
if not data then
	return
end
local zonesFolder = data:WaitForChild("Zones")
local scapesFolder = data:WaitForChild("Soundscapes")

local FADE_TIME = 2
local CHECK_INTERVAL = 0.5

local zones = {}
for _, z in ipairs(zonesFolder:GetChildren()) do
	local positions = {}
	for i = 0, 7 do
		positions[i] = z:GetAttribute("Position" .. i)
	end
	table.insert(zones, {
		name = z:GetAttribute("Soundscape"),
		origin = z:GetAttribute("Origin"),
		radius = z:GetAttribute("Radius") or 100,
		disabled = z:GetAttribute("StartDisabled") == true,
		positions = positions,
	})
end

local container = Instance.new("Folder")
container.Name = "S2R_SoundscapeEmitters"
container.Parent = workspace
local anchor = Instance.new("Part")
anchor.Name = "Anchor"
anchor.Anchored = true
anchor.CanCollide = false
anchor.CanQuery = false
anchor.CanTouch = false
anchor.Transparency = 1
anchor.Size = Vector3.one
anchor.CFrame = CFrame.new()
anchor.Parent = container

local active = nil

local function fade(sound: Sound, volume: number, onDone)
	local tween = TweenService:Create(sound, TweenInfo.new(FADE_TIME), { Volume = volume })
	tween:Play()
	if onDone then
		tween.Completed:Connect(onDone)
	end
end

local function stopActive()
	if not active then
		return
	end
	local state = active
	active = nil
	state.alive = false
	for _, s in ipairs(state.sounds) do
		fade(s, 0, function()
			s:Destroy()
		end)
	end
	task.delay(FADE_TIME + 0.2, function()
		for _, a in ipairs(state.attachments) do
			a:Destroy()
		end
	end)
end

local function emitterAt(state, position: Vector3?)
	if not position then
		return SoundService
	end
	local a = Instance.new("Attachment")
	a.Position = position
	a.Parent = anchor
	table.insert(state.attachments, a)
	return a
end

local function startScape(zone)
	stopActive()
	local state = { name = zone.name, zone = zone, sounds = {}, attachments = {}, alive = true }
	active = state
	local folder = scapesFolder:FindFirstChild(zone.name)
	if not folder then
		return
	end
	for _, template in ipairs(folder:GetChildren()) do
		if template:IsA("Sound") and template.SoundId ~= "" then
			local origin = template:GetAttribute("Origin")
			local posIndex = template:GetAttribute("Position") or -1
			if not origin and posIndex >= 0 then
				origin = zone.positions[posIndex]
			end
			if template:GetAttribute("Kind") == "loop" then
				local s = template:Clone()
				local volume = template.Volume
				s.Volume = 0
				s.Looped = true
				s.Parent = emitterAt(state, origin)
				s:Play()
				fade(s, volume)
				table.insert(state.sounds, s)
			else
				task.spawn(function()
					local rng = Random.new()
					local tmin = template:GetAttribute("TimeMin") or 6
					local tmax = template:GetAttribute("TimeMax") or 18
					while state.alive do
						task.wait(rng:NextNumber(tmin, math.max(tmin, tmax)))
						if not state.alive then
							break
						end
						local position = origin
						local randomRadius = template:GetAttribute("RandomRadius")
						if not position and randomRadius then
							local cam = workspace.CurrentCamera
							if cam then
								position = cam.CFrame.Position
									+ Vector3.new(
										rng:NextNumber(-randomRadius, randomRadius),
										rng:NextNumber(0, randomRadius * 0.3),
										rng:NextNumber(-randomRadius, randomRadius)
									)
							end
						end
						local s = template:Clone()
						s.Looped = false
						s.Parent = emitterAt(state, position)
						s:Play()
						s.Ended:Connect(function()
							s:Destroy()
						end)
					end
				end)
			end
		end
	end
end

local params = RaycastParams.new()
params.FilterType = Enum.RaycastFilterType.Exclude

local function visible(from: Vector3, to: Vector3): boolean
	local result = workspace:Raycast(from, to - from, params)
	if not result then
		return true
	end
	return (result.Position - to).Magnitude < 2
end

while true do
	task.wait(CHECK_INTERVAL)
	local cam = workspace.CurrentCamera
	if cam then
		local character = Players.LocalPlayer.Character
		params.FilterDescendantsInstances = { container, character }
		local p = cam.CFrame.Position
		local best, bestDist = nil, math.huge
		for _, z in ipairs(zones) do
			if not z.disabled and z.origin then
				local d = (z.origin - p).Magnitude
				if d <= z.radius and d < bestDist and visible(p, z.origin) then
					best, bestDist = z, d
				end
			end
		end
		if best and (not active or active.name ~= best.name) then
			startScape(best)
		elseif best and active then
			active.zone = best
		end
	end
end
