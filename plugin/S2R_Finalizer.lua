--!nonstrict
-- Source2ToRoblox Studio plugin.
-- "Finalize Map" makes the converted place permanent in Studio:
--   * unions every part group tagged S2R_Union (persisted when you save/publish from Studio),
--   * resolves MeshParts whose mesh ids were not known at conversion time,
--   * regenerates mesh collision geometry,
--   * aligns the sun with the converted light_environment,
--   * builds the texture packs of converted MaterialVariants and adds SurfaceAppearances (PBR maps, alpha cutouts) to
--     MeshParts, paced so Roblox's texture-pack rate limit is not hit (published places only).
-- Installed by the Source2ToRoblox app into %LOCALAPPDATA%\Roblox\Plugins.

local CollectionService = game:GetService("CollectionService")
local GeometryService = game:GetService("GeometryService")
local AssetService = game:GetService("AssetService")
local InsertService = game:GetService("InsertService")
local ChangeHistoryService = game:GetService("ChangeHistoryService")
local LogService = game:GetService("LogService")
local Lighting = game:GetService("Lighting")

local toolbar = plugin:CreateToolbar("Source2ToRoblox")
local finalizeButton = toolbar:CreateButton("Finalize Map", "Build unions, resolve meshes, fix collisions and align the sun", "rbxassetid://4458901886")
local unionButton = toolbar:CreateButton("Build Unions", "Union the converted part groups (S2R_Union)", "rbxassetid://4458901886")
local pbrButton = toolbar:CreateButton("Apply PBR", "Build the texture packs for PBR maps on MaterialVariants, SurfaceAppearances and Textures (published places only)", "rbxassetid://4458901886")
finalizeButton.ClickableWhenViewportHidden = true
unionButton.ClickableWhenViewportHidden = true
pbrButton.ClickableWhenViewportHidden = true

local busy = false

local function log(fmt, ...)
	print("[S2R] " .. string.format(fmt, ...))
end

local function solveSun()
	local dir = Lighting:GetAttribute("S2R_SunDirection")
	if typeof(dir) ~= "Vector3" then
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
	log("Sun aligned (ClockTime %.2f, latitude %.1f, match %.3f)", bestT, bestLat, best)
end

local function applyMeshKeepingLook(part, source)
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

local function loadModel(id)
	local ok, model = pcall(function()
		return InsertService:LoadAsset(tonumber(id))
	end)
	if ok and model then
		return model
	end
	local ok2, objects = pcall(function()
		return game:GetObjects("rbxassetid://" .. tostring(id))
	end)
	if ok2 and objects and objects[1] then
		local holder = Instance.new("Model")
		for _, o in ipairs(objects) do
			o.Parent = holder
		end
		return holder
	end
	return nil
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
	local resolved = 0
	for id, parts in pairs(byModel) do
		local model = loadModel(id)
		if model then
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
					resolved += 1
				end
			end
			model:Destroy()
		else
			warn("[S2R] Could not load mesh model asset " .. tostring(id))
		end
		task.wait()
	end
	if resolved > 0 then
		log("Resolved %d pending meshes", resolved)
	end
end

local function fixCollisions()
	local cache = {}
	local fixed = 0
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
				fixed += 1
				if fixed % 25 == 0 then
					log("Fixed collision for %d mesh parts...", fixed)
					task.wait()
				end
			end
		end
	end
	if fixed > 0 then
		log("Fixed collision for %d mesh parts", fixed)
	end
end

local function buildUnions()
	local groups = CollectionService:GetTagged("S2R_Union")
	local options = {
		CollisionFidelity = Enum.CollisionFidelity.PreciseConvexDecomposition,
		RenderFidelity = Enum.RenderFidelity.Automatic,
		SplitApart = false,
	}
	log("Building %d unions...", #groups)
	local made, failed = 0, 0
	for i, model in ipairs(groups) do
		if (model:IsA("Folder") or model:IsA("Model")) and model.Parent then
			local parts = {}
			for _, c in ipairs(model:GetChildren()) do
				if c:IsA("BasePart") then
					table.insert(parts, c)
				end
			end
			if #parts >= 2 then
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
					u.CanTouch = false
					u.Name = model.Name
					u.Parent = model.Parent
					model:Destroy()
					made += 1
				else
					failed += 1
					warn("[S2R] Union failed for " .. model:GetFullName() .. ": " .. tostring(result))
					CollectionService:RemoveTag(model, "S2R_Union")
				end
			end
		end
		if i % 10 == 0 then
			log("Unions: %d / %d", i, #groups)
			task.wait()
		end
	end
	log("Built %d unions (%d failed)", made, failed)
end


-- Texture packs -------------------------------------------------------------------------------------------------
-- MaterialVariants and SurfaceAppearances render from "texture packs" that Studio builds and uploads. Those uploads
-- are rate limited and the packs only load in a published place (one with a PlaceId). This step therefore runs in a
-- published place and paces the work: one distinct material every few seconds, with a cool-down and retry when
-- Studio reports a rate-limited pack upload. MeshParts get their SurfaceAppearance from the S2R_SA_* attributes
-- written by the converter.

-- Adaptive pacing: start below the limit, back off on every rate-limit failure, speed up only after a run of
-- successes.
local PACK_SPACING_START = 4   -- seconds between distinct materials
local PACK_SPACING_MIN = 2.5
local PACK_SPACING_MAX = 20
local PACK_COOLDOWN = 65       -- seconds to wait after a rate-limit failure
local PACK_MAX_TRIES = 4

local function appearanceKey(part)
	return table.concat({
		tostring(part:GetAttribute("S2R_SA_ColorMap")),
		tostring(part:GetAttribute("S2R_SA_NormalMap")),
		tostring(part:GetAttribute("S2R_SA_RoughnessMap")),
		tostring(part:GetAttribute("S2R_SA_MetalnessMap")),
		tostring(part:GetAttribute("S2R_SA_AlphaMode")),
		tostring(part:GetAttribute("S2R_SA_Color")),
		tostring(part:GetAttribute("S2R_SA_EmissiveMask")),
		tostring(part:GetAttribute("S2R_SA_EmissiveStrength")),
		tostring(part:GetAttribute("S2R_SA_EmissiveTint")),
	}, "|")
end

local function makeAppearance(part)
	local sa = Instance.new("SurfaceAppearance")
	sa.ColorMap = part:GetAttribute("S2R_SA_ColorMap") or ""
	sa.NormalMap = part:GetAttribute("S2R_SA_NormalMap") or ""
	sa.RoughnessMap = part:GetAttribute("S2R_SA_RoughnessMap") or ""
	sa.MetalnessMap = part:GetAttribute("S2R_SA_MetalnessMap") or ""
	local mode = part:GetAttribute("S2R_SA_AlphaMode")
	if mode and Enum.AlphaMode[mode] then
		sa.AlphaMode = Enum.AlphaMode[mode]
	end
	local tint = part:GetAttribute("S2R_SA_Color")
	if typeof(tint) == "Color3" then
		pcall(function()
			sa.Color = tint
		end)
	end
	-- Self-illumination (Source 2 F_SELF_ILLUM): grayscale mask, tint and strength.
	local emissive = part:GetAttribute("S2R_SA_EmissiveMask")
	if emissive and emissive ~= "" then
		pcall(function()
			sa.EmissiveMaskContent = Content.fromUri(emissive)
			sa.EmissiveStrength = part:GetAttribute("S2R_SA_EmissiveStrength") or 1
			local emissiveTint = part:GetAttribute("S2R_SA_EmissiveTint")
			if typeof(emissiveTint) == "Color3" then
				sa.EmissiveTint = emissiveTint
			end
		end)
	end
	sa.Parent = part
	return sa
end

-- Each job builds (or rebuilds) one distinct texture pack: run() starts it, reset() undoes it before a retry.
local function collectPackJobs()
	local jobs = {}
	-- Converted MaterialVariants: re-assigning the color map makes Studio rebuild the pack.
	for _, mv in ipairs(game:GetService("MaterialService"):GetDescendants()) do
		if mv:IsA("MaterialVariant") and mv:GetAttribute("S2R_Material") and mv.ColorMap ~= "" then
			table.insert(jobs, {
				name = mv.Name,
				run = function()
					local color = mv.ColorMap
					mv.ColorMap = ""
					task.wait(0.25)
					mv.ColorMap = color
				end,
				reset = function() end,
			})
		end
	end
	-- SurfaceAppearances for MeshParts, grouped so identical appearances share one pack.
	local groups, order = {}, {}
	for _, d in ipairs(workspace:GetDescendants()) do
		if d:IsA("MeshPart") and d:GetAttribute("S2R_SA_ColorMap") and not d:FindFirstChildOfClass("SurfaceAppearance") then
			local key = appearanceKey(d)
			if not groups[key] then
				groups[key] = {}
				table.insert(order, key)
			end
			table.insert(groups[key], d)
		end
	end
	for _, key in ipairs(order) do
		local parts, created = groups[key], {}
		table.insert(jobs, {
			name = parts[1].Name,
			run = function()
				for _, part in ipairs(parts) do
					if part.Parent then
						table.insert(created, makeAppearance(part))
					end
				end
			end,
			reset = function()
				for _, sa in ipairs(created) do
					sa:Destroy()
				end
				table.clear(created)
			end,
		})
	end
	-- World part Textures with PBR maps or a glow mask (all stored in the place file): changing one of them makes
	-- Studio build the Texture's pack. Identical Textures are changed together so they share one pack.
	local texGroups, texOrder = {}, {}
	for _, d in ipairs(workspace:GetDescendants()) do
		if d:IsA("Texture") and d:GetAttribute("S2R_Pbr") then
			local key = table.concat({ d.Texture, d.NormalMap, d.RoughnessMap, d.MetalnessMap, d.EmissiveMaskContent.Uri or "" }, "|")
			if not texGroups[key] then
				texGroups[key] = {}
				table.insert(texOrder, key)
			end
			table.insert(texGroups[key], d)
		end
	end
	for _, key in ipairs(texOrder) do
		local textures = texGroups[key]
		local first = textures[1]
		local prop = (first.NormalMap ~= "" and "NormalMap") or (first.RoughnessMap ~= "" and "RoughnessMap")
			or (first.MetalnessMap ~= "" and "MetalnessMap") or "EmissiveMaskContent"
		table.insert(jobs, {
			name = (first.Parent and first.Parent.Name or "Texture") .. " texture",
			run = function()
				local value = first[prop]
				local cleared = prop == "EmissiveMaskContent" and Content.none or ""
				for _, t in ipairs(textures) do
					if t.Parent then
						t[prop] = cleared
					end
				end
				task.wait(0.25)
				for _, t in ipairs(textures) do
					if t.Parent then
						t[prop] = value
					end
				end
			end,
			reset = function() end,
		})
	end
	return jobs
end

local function buildTexturePacks()
	if game.PlaceId == 0 then
		warn("[S2R] Texture packs (PBR maps of MaterialVariants, SurfaceAppearances and Textures) only load in a published place. "
			.. "Publish this place first (File > Publish to Roblox), then press Finalize Map or Apply PBR again.")
		return
	end
	local jobs = collectPackJobs()
	if #jobs == 0 then
		log("No texture packs to build")
		return
	end
	local spacing = PACK_SPACING_START
	local streak = 0
	log("Building texture packs for %d materials (about %d min)", #jobs, math.ceil(#jobs * spacing / 60))

	local lastFailure = 0
	local conn = LogService.MessageOut:Connect(function(message)
		if string.find(message, "TexturePack", 1, true) and (string.find(message, "429", 1, true) or string.find(message, "Rate limit", 1, true)) then
			lastFailure = os.clock()
		end
	end)

	local queue = table.clone(jobs)
	local tries = {}
	local recent = {} -- { job, at }
	local done = 0
	while #queue > 0 do
		local job = table.remove(queue, 1)
		tries[job] = (tries[job] or 0) + 1
		job.run()
		table.insert(recent, { job = job, at = os.clock() })
		task.wait(spacing)
		if lastFailure > 0 then
			-- Some pack uploads were refused: undo the jobs started around that time and retry them after a cool-down.
			local retry = {}
			for _, r in ipairs(recent) do
				if r.at >= lastFailure - spacing * 4 then
					table.insert(retry, r.job)
				end
			end
			spacing = math.min(PACK_SPACING_MAX, spacing * 1.5)
			streak = 0
			log("Texture pack uploads were rate limited; waiting %d s, then retrying %d material(s) %.1f s apart", PACK_COOLDOWN, #retry, spacing)
			for i = #retry, 1, -1 do
				local rj = retry[i]
				rj.reset()
				if tries[rj] < PACK_MAX_TRIES then
					table.insert(queue, 1, rj)
				else
					warn("[S2R] Giving up on the texture pack for " .. tostring(rj.name) .. " after " .. PACK_MAX_TRIES .. " tries")
				end
			end
			recent = {}
			lastFailure = 0
			task.wait(PACK_COOLDOWN)
		else
			done += 1
			streak += 1
			if streak >= 10 and spacing > PACK_SPACING_MIN then
				spacing = math.max(PACK_SPACING_MIN, spacing * 0.9)
				streak = 0
			end
			if #recent > 8 then
				table.remove(recent, 1)
			end
			if done % 10 == 0 then
				log("Texture packs: %d / %d", done, #jobs)
			end
		end
	end
	conn:Disconnect()
	log("Texture packs built for %d materials. Publish the place to keep them.", done)
end

local function run(name, fn)
	if busy then
		warn("[S2R] Already running")
		return
	end
	busy = true
	local recording = ChangeHistoryService:TryBeginRecording(name)
	local ok, err = pcall(fn)
	if recording then
		ChangeHistoryService:FinishRecording(recording, Enum.FinishRecordingOperation.Commit)
	end
	busy = false
	if not ok then
		warn("[S2R] " .. name .. " failed: " .. tostring(err))
	else
		log("%s finished", name)
	end
end

-- Preview Textures (S2R_Texture) make world parts textured before the place is published. Once the MaterialVariant
-- texture packs are built they are no longer needed (and unions would drop them anyway).
local function removePreviewTextures()
	local n = 0
	for _, d in ipairs(workspace:GetDescendants()) do
		if d:IsA("Texture") and d.Name == "S2R_Texture" then
			d:Destroy()
			n += 1
		end
	end
	if n > 0 then
		log("Removed %d preview textures (MaterialVariants take over)", n)
	end
end

finalizeButton.Click:Connect(function()
	run("S2R Finalize Map", function()
		pcall(solveSun)
		resolveMeshes()
		fixCollisions()
		if game.PlaceId == 0 then
			warn("[S2R] This place is not published yet. Unions and material texture packs are skipped so the preview "
				.. "textures stay visible. Publish it (File > Publish to Roblox), then press Finalize Map again.")
			return
		end
		buildTexturePacks()
		removePreviewTextures()
		buildUnions()
		workspace:SetAttribute("S2R_Finalized", true)
	end)
end)

unionButton.Click:Connect(function()
	if game.PlaceId == 0 then
		warn("[S2R] Unions drop the preview textures and MaterialVariants only render in a published place. "
			.. "Publish first, then use Finalize Map.")
		return
	end
	run("S2R Build Unions", function()
		removePreviewTextures()
		buildUnions()
	end)
end)

pbrButton.Click:Connect(function()
	run("S2R Apply PBR", buildTexturePacks)
end)
