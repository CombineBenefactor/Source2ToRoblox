--!nonstrict
-- Source2ToRoblox runtime helper (server).
-- * Unions tagged part groups (S2R_Union) with GeometryService when the place was not finalized in Studio.
-- * Resolves MeshParts whose mesh ids could not be read at conversion time (S2R_PendingModel).
-- * Regenerates collision geometry for converted MeshParts (S2R_FixCollision).
-- * Aligns the sun with the converted light_environment direction (Lighting.S2R_SunDirection).
-- Behaviour is controlled by attributes on this script: RunUnions, ResolveMeshes, FixCollisions, SolveSun.

local CollectionService = game:GetService("CollectionService")
local GeometryService = game:GetService("GeometryService")
local AssetService = game:GetService("AssetService")
local InsertService = game:GetService("InsertService")
local Lighting = game:GetService("Lighting")

local function flag(name: string, default: boolean): boolean
	local v = script:GetAttribute(name)
	if v == nil then
		return default
	end
	return v == true
end

local function solveSun()
	local dir = Lighting:GetAttribute("S2R_SunDirection")
	if typeof(dir) ~= "Vector3" or Lighting:GetAttribute("S2R_SunSolved") then
		return
	end
	dir = dir.Unit
	local best, bestT, bestLat = -2, Lighting.ClockTime, Lighting.GeographicLatitude
	local function try(t, lat)
		Lighting.ClockTime = t
		Lighting.GeographicLatitude = lat
		local d = Lighting:GetSunDirection():Dot(dir)
		if d > best then
			best, bestT, bestLat = d, t, lat
		end
	end
	for lat = -90, 90, 5 do
		for t = 0, 24, 0.25 do
			try(t, lat)
		end
	end
	local t0, l0 = bestT, bestLat
	for lat = l0 - 5, l0 + 5, 0.5 do
		for t = t0 - 0.3, t0 + 0.3, 0.02 do
			try(t, lat)
		end
	end
	Lighting.ClockTime = bestT
	Lighting.GeographicLatitude = bestLat
	Lighting:SetAttribute("S2R_SunSolved", true)
end

local function applyMeshKeepingLook(part: MeshPart, source: MeshPart)
	local size, cframe, texture, color = part.Size, part.CFrame, part.TextureID, part.Color
	local ok, err = pcall(function()
		part:ApplyMesh(source)
	end)
	part.Size = size
	part.CFrame = cframe
	part.TextureID = texture
	part.Color = color
	return ok, err
end

local function resolveMeshes()
	local byModel = {}
	for _, d in ipairs(workspace:GetDescendants()) do
		if d:IsA("MeshPart") then
			local id = d:GetAttribute("S2R_PendingModel")
			if id then
				byModel[id] = byModel[id] or {}
				table.insert(byModel[id], d)
			end
		end
	end
	for id, parts in pairs(byModel) do
		local ok, model = pcall(function()
			return InsertService:LoadAsset(tonumber(id))
		end)
		if ok and model then
			local sources = {}
			for _, d in ipairs(model:GetDescendants()) do
				if d:IsA("MeshPart") then
					sources[d.Name] = d
				end
			end
			for _, part in ipairs(parts) do
				local src = sources[part:GetAttribute("S2R_MeshName")]
				if src and applyMeshKeepingLook(part, src) then
					part:SetAttribute("S2R_PendingModel", nil)
					part:SetAttribute("S2R_MeshName", nil)
					part:SetAttribute("S2R_FixCollision", nil)
				end
			end
			model:Destroy()
		else
			warn("[S2R] Could not load mesh model asset " .. tostring(id) .. ": " .. tostring(model))
		end
	end
end

local function fixCollisions()
	local cache = {}
	for _, part in ipairs(workspace:GetDescendants()) do
		if part:IsA("MeshPart") and part:GetAttribute("S2R_FixCollision") and part.MeshId ~= "" then
			local key = part.MeshId .. "|" .. part.CollisionFidelity.Name
			local src = cache[key]
			if src == nil then
				local ok, result = pcall(function()
					local options = { CollisionFidelity = part.CollisionFidelity, RenderFidelity = part.RenderFidelity }
					if Content and Content.fromUri then
						return AssetService:CreateMeshPartAsync(Content.fromUri(part.MeshId), options)
					end
					return AssetService:CreateMeshPartAsync(part.MeshId, options)
				end)
				src = ok and result or false
				cache[key] = src
			end
			if src then
				applyMeshKeepingLook(part, src)
				part:SetAttribute("S2R_FixCollision", nil)
			end
		end
	end
end

local function buildUnions()
	local groups = CollectionService:GetTagged("S2R_Union")
	local options = {
		CollisionFidelity = Enum.CollisionFidelity.PreciseConvexDecomposition,
		RenderFidelity = Enum.RenderFidelity.Automatic,
		SplitApart = false,
	}
	local made = 0
	for i, model in ipairs(groups) do
		if (model:IsA("Folder") or model:IsA("Model")) and model.Parent then
			local parts = {}
			local textured = false
			for _, c in ipairs(model:GetChildren()) do
				if c:IsA("BasePart") then
					table.insert(parts, c)
					if c:FindFirstChild("S2R_Texture") then
						textured = true
					end
				end
			end
			-- A union would drop the preview textures; those groups stay separate parts until finalized in Studio.
			if #parts >= 2 and not textured then
				local first = table.remove(parts, 1)
				local ok, result = pcall(function()
					return GeometryService:UnionAsync(first, parts, options)
				end)
				if ok and result and result[1] then
					local u = result[1]
					u.Anchored = true
					u.UsePartColor = false
					u.Material = first.Material
					u.MaterialVariant = first.MaterialVariant
					u.CastShadow = true
					u.CanTouch = false
					u.Name = model.Name
					u.Parent = model.Parent
					model:Destroy()
					made += 1
				else
					warn("[S2R] Union failed for " .. model:GetFullName() .. ": " .. tostring(result))
					CollectionService:RemoveTag(model, "S2R_Union")
				end
			end
			if i % 8 == 0 then
				task.wait()
			end
		end
	end
	if made > 0 then
		print(string.format("[S2R] Built %d unions", made))
	end
end

if flag("SolveSun", true) then
	pcall(solveSun)
end
if flag("ResolveMeshes", true) then
	task.spawn(resolveMeshes)
end
if flag("RunUnions", true) and not workspace:GetAttribute("S2R_Finalized") then
	buildUnions()
end
if flag("FixCollisions", true) then
	task.spawn(fixCollisions)
end
