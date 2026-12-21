--!nonstrict
-- Source2ToRoblox cloud finalizer (Cloud edition).
-- Does what the Studio plugin's "Finalize Map" does, but inside a Roblox-hosted Team Create server, driven through
-- Open Cloud Luau Execution tasks, so no Studio and no plugin are needed. The converter prepends this library to
-- every task and appends one call such as
--     return S2R_Run("unions", 230, { buildId = "...", live = false, unions = true })
-- A step works through what is left until its time budget is used up, then reports; the converter submits the same
-- step again until it reports done = true. The Team Create server keeps its DataModel between tasks, and the final
-- "save" step stores everything as a new place version with AssetService:SavePlaceAsync.
-- Results are returned as JSON strings.

local HttpService = game:GetService("HttpService")
local CollectionService = game:GetService("CollectionService")
local GeometryService = game:GetService("GeometryService")
local AssetService = game:GetService("AssetService")
local InsertService = game:GetService("InsertService")
local Lighting = game:GetService("Lighting")

local S2R = {}

local function deadline(seconds)
	local t = os.clock() + (seconds or 230)
	return function()
		return os.clock() < t
	end
end

local function mapRoot()
	for _, child in ipairs(workspace:GetChildren()) do
		if child:GetAttribute("S2R_Map") then
			return child
		end
	end
	return nil
end

local function contentOf(uri)
	if Content and Content.fromUri then
		return Content.fromUri(uri)
	end
	return uri
end

local function applyMeshKeepingLook(part, source)
	local size, cframe, texture, color = part.Size, part.CFrame, part.TextureID, part.Color
	local ok, err = pcall(function()
		part:ApplyMesh(source)
	end)
	part.Size, part.CFrame, part.TextureID, part.Color = size, cframe, texture, color
	return ok, err
end

-- What the server has loaded, and how much finalizing is left.
function S2R.info(_, opts)
	local root = mapRoot()
	local r = {
		done = true,
		placeId = game.PlaceId,
		placeVersion = game.PlaceVersion,
		map = root and root:GetAttribute("S2R_Map") or nil,
		buildId = root and root:GetAttribute("S2R_BuildId") or nil,
		finalized = workspace:GetAttribute("S2R_Finalized") == true,
		unionGroups = #CollectionService:GetTagged("S2R_Union"),
		unions = 0,
		pendingMeshes = 0,
		pendingAppearances = 0,
		surfaceAppearances = 0,
		pendingCollision = 0,
		previewTextures = 0,
	}
	r.matches = opts and opts.buildId ~= nil and r.buildId == opts.buildId or false
	if root then
		for _, d in ipairs(root:GetDescendants()) do
			if d:IsA("UnionOperation") then
				r.unions += 1
			elseif d:IsA("SurfaceAppearance") then
				r.surfaceAppearances += 1
			elseif d:IsA("Texture") and d.Name == "S2R_Texture" then
				r.previewTextures += 1
			elseif d:IsA("MeshPart") then
				if d:GetAttribute("S2R_PendingModel") then
					r.pendingMeshes += 1
				end
				if d:GetAttribute("S2R_SA_ColorMap") and not d:FindFirstChildOfClass("SurfaceAppearance") then
					r.pendingAppearances += 1
				end
				if d:GetAttribute("S2R_FixCollision") then
					r.pendingCollision += 1
				end
			end
		end
	end
	return r
end

-- Capability check on a scratch part pair; touches nothing of the map.
function S2R.probe()
	local r = { done = true, placeId = game.PlaceId, placeVersion = game.PlaceVersion }
	local folder = Instance.new("Folder")
	folder.Name = "S2R_Probe"
	folder.Parent = workspace
	local a = Instance.new("Part")
	a.Size = Vector3.new(4, 1, 4)
	a.Anchored = true
	a.Parent = folder
	local b = a:Clone()
	b.Position = Vector3.new(2, 0, 0)
	b.Parent = folder
	local ok, res = pcall(function()
		return GeometryService:UnionAsync(a, { b }, { SplitApart = false })
	end)
	r.union = ok and res and res[1] and res[1].ClassName or ("failed: " .. tostring(res))
	local root = mapRoot()
	local uri
	if root then
		for _, d in ipairs(root:GetDescendants()) do
			if d:IsA("MeshPart") and d:GetAttribute("S2R_SA_ColorMap") then
				uri = d:GetAttribute("S2R_SA_ColorMap")
				break
			end
		end
	end
	if uri then
		local ok2, sa = pcall(function()
			return AssetService:CreateSurfaceAppearanceAsync({ ColorMap = contentOf(uri) })
		end)
		r.surfaceAppearance = ok2 and sa and sa.ClassName or ("failed: " .. tostring(sa))
		if ok2 and sa then
			sa:Destroy()
		end
	else
		r.surfaceAppearance = "skipped (no MeshPart with PBR maps in this place)"
	end
	folder:Destroy()
	return r
end

-- Sun: match Lighting's sun to the converted light_environment direction.
function S2R.sun()
	local dir = Lighting:GetAttribute("S2R_SunDirection")
	if typeof(dir) ~= "Vector3" or Lighting:GetAttribute("S2R_SunSolved") then
		return { done = true, skipped = true }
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
	return { done = true, match = best }
end

-- MeshParts whose mesh ids were unknown at conversion time: load their uploaded model and copy the meshes over.
function S2R.meshes(seconds)
	local more = deadline(seconds)
	local root = mapRoot()
	local byModel = {}
	if root then
		for _, d in ipairs(root:GetDescendants()) do
			if d:IsA("MeshPart") and d:GetAttribute("S2R_PendingModel") then
				local id = d:GetAttribute("S2R_PendingModel")
				byModel[id] = byModel[id] or {}
				table.insert(byModel[id], d)
			end
		end
	end
	local resolved, failed, remaining = 0, 0, 0
	for id, parts in pairs(byModel) do
		if not more() then
			remaining += #parts
			continue
		end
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
					part:SetAttribute("S2R_FixCollision", nil)
					resolved += 1
				else
					failed += 1
				end
				part:SetAttribute("S2R_PendingModel", nil)
				part:SetAttribute("S2R_MeshName", nil)
			end
			model:Destroy()
		else
			failed += #parts
			for _, part in ipairs(parts) do
				part:SetAttribute("S2R_PendingModel", nil)
			end
		end
	end
	return { done = remaining == 0, resolved = resolved, failed = failed, remaining = remaining }
end

-- Mesh collision: rebuild converted MeshParts' collision geometry from their meshes.
function S2R.collisions(seconds)
	local more = deadline(seconds)
	local root = mapRoot()
	local cache, fixed, failed, remaining = {}, 0, 0, 0
	if root then
		for _, part in ipairs(root:GetDescendants()) do
			if part:IsA("MeshPart") and part:GetAttribute("S2R_FixCollision") then
				if not more() then
					remaining += 1
					continue
				end
				if part.MeshId ~= "" then
					local key = part.MeshId .. "|" .. part.CollisionFidelity.Name
					local src = cache[key]
					if src == nil then
						local ok, result = pcall(function()
							return AssetService:CreateMeshPartAsync(contentOf(part.MeshId), {
								CollisionFidelity = part.CollisionFidelity,
								RenderFidelity = part.RenderFidelity,
							})
						end)
						src = ok and result or false
						cache[key] = src
					end
					if src and applyMeshKeepingLook(part, src) then
						fixed += 1
					else
						failed += 1
					end
				end
				part:SetAttribute("S2R_FixCollision", nil)
			end
		end
	end
	return { done = remaining == 0, fixed = fixed, failed = failed, remaining = remaining }
end

-- PBR: SurfaceAppearances (color, normal, roughness and metalness maps) for converted MeshParts. One is created per
-- distinct look and cloned onto every part that shares it.
function S2R.pbr(seconds)
	local more = deadline(seconds)
	local root = mapRoot()
	local groups, order = {}, {}
	if root then
		for _, d in ipairs(root:GetDescendants()) do
			if d:IsA("MeshPart") and d:GetAttribute("S2R_SA_ColorMap") and not d:FindFirstChildOfClass("SurfaceAppearance") then
				local key = table.concat({
					tostring(d:GetAttribute("S2R_SA_ColorMap")),
					tostring(d:GetAttribute("S2R_SA_NormalMap")),
					tostring(d:GetAttribute("S2R_SA_RoughnessMap")),
					tostring(d:GetAttribute("S2R_SA_MetalnessMap")),
					tostring(d:GetAttribute("S2R_SA_AlphaMode")),
					tostring(d:GetAttribute("S2R_SA_Color")),
					tostring(d:GetAttribute("S2R_SA_EmissiveMask")),
					tostring(d:GetAttribute("S2R_SA_EmissiveStrength")),
					tostring(d:GetAttribute("S2R_SA_EmissiveTint")),
				}, "|")
				if not groups[key] then
					groups[key] = {}
					table.insert(order, key)
				end
				table.insert(groups[key], d)
			end
		end
	end
	local created, failed, lastError, remaining = 0, 0, nil, 0
	for _, key in ipairs(order) do
		local parts = groups[key]
		if not more() then
			remaining += #parts
			continue
		end
		local first = parts[1]
		local maps = { ColorMap = contentOf(first:GetAttribute("S2R_SA_ColorMap")) }
		for _, name in ipairs({ "NormalMap", "RoughnessMap", "MetalnessMap", "EmissiveMask" }) do
			local v = first:GetAttribute("S2R_SA_" .. name)
			if v and v ~= "" then
				maps[name] = contentOf(v)
			end
		end
		local ok, sa = pcall(function()
			return AssetService:CreateSurfaceAppearanceAsync(maps)
		end)
		if ok and sa then
			local mode = first:GetAttribute("S2R_SA_AlphaMode")
			if mode and Enum.AlphaMode[mode] then
				pcall(function()
					sa.AlphaMode = Enum.AlphaMode[mode]
				end)
			end
			local tint = first:GetAttribute("S2R_SA_Color")
			if typeof(tint) == "Color3" then
				pcall(function()
					sa.Color = tint
				end)
			end
			-- Self-illumination: the mask went into CreateSurfaceAppearanceAsync; strength and tint are set here.
			if maps.EmissiveMask then
				pcall(function()
					sa.EmissiveStrength = first:GetAttribute("S2R_SA_EmissiveStrength") or 1
					local emissiveTint = first:GetAttribute("S2R_SA_EmissiveTint")
					if typeof(emissiveTint) == "Color3" then
						sa.EmissiveTint = emissiveTint
					end
				end)
			end
			for _, part in ipairs(parts) do
				if part.Parent then
					sa:Clone().Parent = part
					-- A SurfaceAppearance blends alpha by itself; drop the small transparency used without one.
					if part.Transparency > 0 and part.Transparency < 0.05 then
						part.Transparency = 0
					end
				end
			end
			sa:Destroy()
			created += 1
		else
			failed += 1
			lastError = tostring(sa)
			-- Failures can be temporary (rate limits): retry a look up to 3 times, then leave it color-only.
			local tries = (first:GetAttribute("S2R_SA_Tries") or 0) + 1
			for _, part in ipairs(parts) do
				part:SetAttribute("S2R_SA_Tries", tries)
				if tries >= 3 then
					part:SetAttribute("S2R_SA_ColorMap", nil)
				else
					remaining += 1
				end
			end
		end
		task.wait(0.25)
	end
	-- World part Textures carry their PBR maps and glow mask in the place file; changing one of them asks Roblox to
	-- build the Texture's pack. Identical Textures are changed together so they share one pack. (Best effort: not yet
	-- verified outside Studio.)
	local texGroups, texOrder = {}, {}
	if root then
		for _, d in ipairs(root:GetDescendants()) do
			if d:IsA("Texture") and d:GetAttribute("S2R_Pbr") and not d:GetAttribute("S2R_PbrDone") then
				local key = table.concat({ d.Texture, d.NormalMap, d.RoughnessMap, d.MetalnessMap, d.EmissiveMaskContent.Uri or "" }, "|")
				if not texGroups[key] then
					texGroups[key] = {}
					table.insert(texOrder, key)
				end
				table.insert(texGroups[key], d)
			end
		end
	end
	for _, key in ipairs(texOrder) do
		local textures = texGroups[key]
		if not more() then
			remaining += #textures
			continue
		end
		local first = textures[1]
		local prop = (first.NormalMap ~= "" and "NormalMap") or (first.RoughnessMap ~= "" and "RoughnessMap")
			or (first.MetalnessMap ~= "" and "MetalnessMap") or "EmissiveMaskContent"
		local ok, err = pcall(function()
			local value = first[prop]
			local cleared = prop == "EmissiveMaskContent" and Content.none or ""
			for _, t in ipairs(textures) do
				t[prop] = cleared
			end
			task.wait(0.25)
			for _, t in ipairs(textures) do
				t[prop] = value
				t:SetAttribute("S2R_PbrDone", true)
			end
		end)
		if ok then
			created += 1
		else
			failed += 1
			lastError = tostring(err)
			for _, t in ipairs(textures) do
				t:SetAttribute("S2R_PbrDone", true)
			end
		end
	end
	return { done = remaining == 0, created = created, failed = failed, remaining = remaining, lastError = lastError }
end

-- Unions: each S2R_Union group becomes one UnionOperation. Unions drop child Textures, so groups that still carry
-- preview textures are only unioned when opts.unions is set (the textures are removed first and the parts'
-- MaterialVariants take over); otherwise they stay parts.
function S2R.unions(seconds, opts)
	local more = deadline(seconds)
	local allowTextured = opts and opts.unions == true
	local options = {
		CollisionFidelity = Enum.CollisionFidelity.PreciseConvexDecomposition,
		RenderFidelity = Enum.RenderFidelity.Automatic,
		SplitApart = false,
	}
	local made, failed, skipped, lastError = 0, 0, 0, nil
	for _, group in ipairs(CollectionService:GetTagged("S2R_Union")) do
		if not more() then
			break
		end
		if group.Parent then
			local parts, textured = {}, false
			for _, c in ipairs(group:GetChildren()) do
				if c:IsA("BasePart") then
					table.insert(parts, c)
					if c:FindFirstChild("S2R_Texture") then
						textured = true
					end
				end
			end
			if textured and not allowTextured then
				skipped += 1
				CollectionService:RemoveTag(group, "S2R_Union")
			elseif #parts >= 2 then
				if textured then
					for _, p in ipairs(parts) do
						local t = p:FindFirstChild("S2R_Texture")
						if t then
							t:Destroy()
						end
					end
				end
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
					u.Name = group.Name
					u.Parent = group.Parent
					group:Destroy()
					made += 1
				else
					failed += 1
					lastError = tostring(result)
					CollectionService:RemoveTag(group, "S2R_Union")
				end
			else
				CollectionService:RemoveTag(group, "S2R_Union")
			end
		end
	end
	local remaining = #CollectionService:GetTagged("S2R_Union")
	return { done = remaining == 0, made = made, failed = failed, skipped = skipped, remaining = remaining, lastError = lastError }
end

-- Store everything done on this server as a new place version. S2R_Finalized tells the runtime script that it does
-- not need to build unions when a game server starts.
function S2R.save(_, opts)
	workspace:SetAttribute("S2R_Finalized", true)
	local ok, err = pcall(function()
		AssetService:SavePlaceAsync({ SaveWithoutPublish = not (opts and opts.live == true) })
	end)
	if not ok then
		workspace:SetAttribute("S2R_Finalized", nil)
	end
	return { done = true, saved = ok, error = ok and nil or tostring(err) }
end

function S2R_Run(step, seconds, opts)
	local fn = S2R[step]
	if not fn then
		return HttpService:JSONEncode({ done = true, error = "unknown step " .. tostring(step) })
	end
	local ok, result = pcall(fn, seconds, opts or {})
	if not ok then
		return HttpService:JSONEncode({ done = false, error = tostring(result) })
	end
	return HttpService:JSONEncode(result)
end
