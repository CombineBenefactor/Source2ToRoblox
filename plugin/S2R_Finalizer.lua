--!nonstrict
-- Source2ToRoblox Studio plugin.
-- "Finalize Map" makes the converted place permanent in Studio:
--   * unions every part group tagged S2R_Union (persisted when you save/publish from Studio),
--   * resolves MeshParts whose mesh ids were not known at conversion time,
--   * regenerates mesh collision geometry,
--   * aligns the sun with the converted light_environment,
--   * builds the texture packs of converted MaterialVariants, SurfaceAppearances and Textures (adding the
--     SurfaceAppearances first when the converter left them to the plugin), paced so Roblox's texture-pack rate limit
--     is not hit (published places only).
-- A progress window shows the running step, how far along it is, the time left and a Cancel button.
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

-- Progress window ---------------------------------------------------------------------------------------------------
-- Opens when Finalize Map, Apply PBR or Build Unions starts: the step, a bar for it, time left, the latest message
-- and a Cancel button (stops after the current item; what is done stays, Ctrl+Z undoes it).
local progressWidget = plugin:CreateDockWidgetPluginGui("S2R_Progress",
	DockWidgetPluginGuiInfo.new(Enum.InitialDockState.Bottom, false, false, 460, 150, 320, 140))
progressWidget.Name = "S2R_Progress"
progressWidget.Title = "Source2ToRoblox"

local ui = {}
do
	local root = Instance.new("Frame")
	root.Name = "Root"
	root.Size = UDim2.fromScale(1, 1)
	root.BorderSizePixel = 0
	root.Parent = progressWidget
	local pad = Instance.new("UIPadding")
	pad.PaddingTop, pad.PaddingBottom = UDim.new(0, 10), UDim.new(0, 10)
	pad.PaddingLeft, pad.PaddingRight = UDim.new(0, 12), UDim.new(0, 12)
	pad.Parent = root
	local layout = Instance.new("UIListLayout")
	layout.Padding = UDim.new(0, 6)
	layout.SortOrder = Enum.SortOrder.LayoutOrder
	layout.Parent = root
	local function label(name, order, bold, wrap)
		local l = Instance.new("TextLabel")
		l.Name = name
		l.LayoutOrder = order
		l.BackgroundTransparency = 1
		l.Size = UDim2.new(1, 0, 0, 18)
		l.FontFace = Font.new("rbxasset://fonts/families/BuilderSans.json", bold and Enum.FontWeight.Bold or Enum.FontWeight.Regular)
		l.TextSize = bold and 17 or 15
		l.TextXAlignment = Enum.TextXAlignment.Left
		if wrap then -- long messages (e.g. why a step stopped) wrap onto more lines
			l.TextWrapped = true
			l.AutomaticSize = Enum.AutomaticSize.Y
		else
			l.TextTruncate = Enum.TextTruncate.AtEnd
		end
		l.Text = ""
		l.Parent = root
		return l
	end
	ui.root = root
	ui.title = label("Title", 1, true)
	ui.step = label("Step", 2, false, true)
	local bar = Instance.new("Frame")
	bar.Name = "Bar"
	bar.LayoutOrder = 3
	bar.Size = UDim2.new(1, 0, 0, 14)
	bar.BorderSizePixel = 0
	bar.ClipsDescendants = true
	bar.Parent = root
	local corner = Instance.new("UICorner")
	corner.CornerRadius = UDim.new(0, 4)
	corner.Parent = bar
	ui.barStroke = Instance.new("UIStroke")
	ui.barStroke.Parent = bar
	local fill = Instance.new("Frame")
	fill.Name = "Fill"
	fill.Size = UDim2.fromScale(0, 1)
	fill.BorderSizePixel = 0
	fill.Parent = bar
	corner:Clone().Parent = fill
	ui.bar, ui.fill = bar, fill
	ui.counts = label("Counts", 4, false)
	ui.detail = label("Detail", 5, false, true)
	local cancel = Instance.new("TextButton")
	cancel.Name = "CancelButton"
	cancel.LayoutOrder = 6
	cancel.Size = UDim2.fromOffset(96, 24)
	cancel.FontFace = Font.new("rbxasset://fonts/families/BuilderSans.json")
	cancel.TextSize = 15
	cancel.Text = "Cancel"
	cancel.AutoButtonColor = true
	cancel.Visible = false
	cancel.Parent = root
	Instance.new("UICorner", cancel).CornerRadius = UDim.new(0, 4)
	ui.cancelStroke = Instance.new("UIStroke")
	ui.cancelStroke.ApplyStrokeMode = Enum.ApplyStrokeMode.Border
	ui.cancelStroke.Parent = cancel
	ui.cancel = cancel
end

local function applyTheme()
	local theme = settings().Studio.Theme
	local function c(name)
		return theme:GetColor(Enum.StudioStyleGuideColor[name])
	end
	ui.root.BackgroundColor3 = c("MainBackground")
	for _, l in ipairs({ ui.title, ui.step, ui.counts }) do
		l.TextColor3 = c("MainText")
	end
	ui.detail.TextColor3 = c("DimmedText")
	ui.bar.BackgroundColor3 = c("InputFieldBackground")
	ui.barStroke.Color = c("Border")
	ui.fill.BackgroundColor3 = c("DialogMainButton")
	ui.cancel.BackgroundColor3 = c("Button")
	ui.cancel.TextColor3 = c("ButtonText")
	ui.cancelStroke.Color = c("ButtonBorder")
end
applyTheme()
local themeConnection = settings().Studio.ThemeChanged:Connect(applyTheme)
plugin.Unloading:Connect(function()
	themeConnection:Disconnect()
end)

local progress = nil -- the running job: { name, steps, index, start, stepStart, done, total, eta }
local cancelRequested = false

local function formatDuration(seconds)
	local s = math.max(0, math.floor(seconds + 0.5))
	if s < 60 then
		return string.format("%d s", s)
	elseif s < 3600 then
		return string.format("%d:%02d", s // 60, s % 60)
	end
	return string.format("%d:%02d:%02d", s // 3600, (s // 60) % 60, s % 60)
end

local function formatLeft(seconds)
	local s = math.max(0, math.floor(seconds + 0.5))
	if s < 60 then
		return string.format("%d s", s)
	end
	local m = math.ceil(s / 60)
	if m < 60 then
		return string.format("%d min", m)
	end
	return string.format("%d h %d min", m // 60, m % 60)
end

local function refreshProgress()
	local p = progress
	if not p then
		return
	end
	local now = os.clock()
	ui.title.Text = p.name
	ui.step.Text = string.format("Step %d of %d: %s", math.max(p.index, 1), #p.steps, p.steps[math.max(p.index, 1)] or "")
	local fraction = (p.total and p.total > 0) and math.clamp(p.done / p.total, 0, 1) or 0
	ui.fill.Size = UDim2.fromScale(fraction, 1)
	local parts = {}
	if p.total and p.total > 0 then
		table.insert(parts, string.format("%d / %d (%d%%)", p.done, p.total, math.floor(fraction * 100)))
		local left = p.eta
		if not left and p.done > 0 then
			left = (now - p.stepStart) / p.done * (p.total - p.done)
		end
		if left and p.done < p.total then
			table.insert(parts, "about " .. formatLeft(left) .. " left")
		end
	end
	table.insert(parts, formatDuration(now - p.start) .. " elapsed")
	ui.counts.Text = table.concat(parts, "   ·   ")
end

local function progressBegin(name, steps)
	cancelRequested = false
	local now = os.clock()
	progress = { name = name, steps = steps, index = 0, start = now, stepStart = now, done = 0 }
	ui.detail.Text = ""
	ui.cancel.Text = "Cancel"
	ui.cancel.Visible = true
	progressWidget.Enabled = true
	refreshProgress()
	task.spawn(function()
		local mine = progress
		while progress == mine do
			refreshProgress()
			task.wait(1)
		end
	end)
end

-- Moves to the named step (steps that do not apply are skipped).
local function progressStep(title)
	local p = progress
	if not p then
		return
	end
	p.index = table.find(p.steps, title) or (p.index + 1)
	p.done, p.total, p.eta = 0, nil, nil
	p.stepStart = os.clock()
	ui.detail.Text = ""
	refreshProgress()
end

local function progressSet(done, total, eta)
	local p = progress
	if not p then
		return
	end
	p.done, p.total, p.eta = done, total, eta
	refreshProgress()
end

local function progressDetail(text)
	if progress then
		ui.detail.Text = text
	end
end

local function progressEnd(message, complete)
	local p = progress
	if not p then
		return
	end
	progress = nil
	ui.title.Text = p.name
	ui.step.Text = message
	if complete then
		ui.fill.Size = UDim2.fromScale(1, 1)
	end
	ui.counts.Text = "Took " .. formatDuration(os.clock() - p.start)
	ui.cancel.Visible = false
end

local function cancelled()
	return cancelRequested
end

ui.cancel.Activated:Connect(function()
	if progress and not cancelRequested then
		cancelRequested = true
		ui.cancel.Text = "Stopping..."
		ui.detail.Text = "Stopping after the current item..."
	end
end)

local function log(fmt, ...)
	local message = string.format(fmt, ...)
	print("[S2R] " .. message)
	progressDetail(message)
end

local function warnS2R(message)
	warn("[S2R] " .. message)
	progressDetail(message)
end

local function solveSun()
	progressStep("Aligning the sun")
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
	local ids = {}
	for id in pairs(byModel) do
		table.insert(ids, id)
	end
	progressStep("Resolving meshes")
	progressSet(0, #ids)
	local resolved = 0
	for k, id in ipairs(ids) do
		if cancelled() then
			break
		end
		local parts = byModel[id]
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
			warnS2R("Could not load mesh model asset " .. tostring(id))
		end
		progressSet(k, #ids)
		task.wait()
	end
	if resolved > 0 then
		log("Resolved %d pending meshes", resolved)
	end
end

local function fixCollisions()
	progressStep("Fixing collisions")
	local list = {}
	for _, part in ipairs(workspace:GetDescendants()) do
		if part:IsA("MeshPart") and part:GetAttribute("S2R_FixCollision") and part.MeshId ~= "" then
			table.insert(list, part)
		end
	end
	progressSet(0, #list)
	local cache = {}
	local fixed = 0
	for i, part in ipairs(list) do
		if cancelled() then
			break
		end
		if part.Parent then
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
			end
		end
		if i % 25 == 0 then
			progressSet(i, #list)
			task.wait()
		end
	end
	progressSet(#list, #list)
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
	progressStep("Building unions")
	progressSet(0, #groups)
	log("Building %d unions...", #groups)
	local made, failed = 0, 0
	for i, model in ipairs(groups) do
		if cancelled() then
			break
		end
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
					warnS2R("Union failed for " .. model:GetFullName() .. ": " .. tostring(result))
					CollectionService:RemoveTag(model, "S2R_Union")
				end
			end
		end
		progressSet(i, #groups)
		if i % 10 == 0 then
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

-- Makes Studio build an object's texture pack again. The map is changed while the object is out of the place, so no
-- pack is built for the in-between state (changing it in place would upload a throwaway pack first).
local function rebuildPack(obj, prop, cleared)
	local parent = obj.Parent
	if not parent then
		return
	end
	obj.Parent = nil
	local value = obj[prop]
	obj[prop] = cleared
	obj[prop] = value
	obj.Parent = parent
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
	-- SurfaceAppearances written into the place file (S2R_Pbr): Studio builds their missing packs when the published
	-- place opens, all at once, so some can be refused by the rate limit. Rebuilding them paced gives those another
	-- go (a pack that already exists is found by its images and not uploaded again).
	local saGroups, saOrder = {}, {}
	for _, d in ipairs(workspace:GetDescendants()) do
		if d:IsA("SurfaceAppearance") and d:GetAttribute("S2R_Pbr") then
			local key = table.concat({ d.ColorMap, d.NormalMap, d.RoughnessMap, d.MetalnessMap,
				d.EmissiveMaskContent.Uri or "", d.AlphaMode.Name }, "|")
			if not saGroups[key] then
				saGroups[key] = {}
				table.insert(saOrder, key)
			end
			table.insert(saGroups[key], d)
		end
	end
	for _, key in ipairs(saOrder) do
		local list = saGroups[key]
		local first = list[1]
		local prop = (first.NormalMap ~= "" and "NormalMap") or (first.RoughnessMap ~= "" and "RoughnessMap")
			or (first.MetalnessMap ~= "" and "MetalnessMap") or "ColorMap"
		table.insert(jobs, {
			name = (first.Parent and first.Parent.Name or "SurfaceAppearance") .. " appearance",
			run = function()
				for _, sa in ipairs(list) do
					rebuildPack(sa, prop, "")
				end
			end,
			reset = function() end,
		})
	end
	-- World part Textures with PBR maps or a glow mask (all stored in the place file): like SurfaceAppearances,
	-- Studio builds their missing packs when the place opens; identical Textures are rebuilt together.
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
				local cleared = prop == "EmissiveMaskContent" and Content.none or ""
				for _, t in ipairs(textures) do
					rebuildPack(t, prop, cleared)
				end
			end,
			reset = function() end,
		})
	end
	return jobs
end

local function buildTexturePacks()
	progressStep("Building texture packs")
	if game.PlaceId == 0 then
		warnS2R("Texture packs (PBR maps of MaterialVariants, SurfaceAppearances and Textures) only load in a published place. "
			.. "Publish this place first (File > Publish to Roblox), then press Finalize Map or Apply PBR again.")
		return "Texture packs only load in a published place. Publish it (File > Publish to Roblox), then press Apply PBR again."
	end
	progressDetail("Looking for materials...")
	local jobs = collectPackJobs()
	if #jobs == 0 then
		log("No texture packs to build")
		return "No texture packs to build"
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
	progressSet(0, #jobs, #jobs * spacing)
	while #queue > 0 and not cancelled() do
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
					warnS2R("Giving up on the texture pack for " .. tostring(rj.name) .. " after " .. PACK_MAX_TRIES .. " tries")
				end
			end
			recent = {}
			lastFailure = 0
			for left = PACK_COOLDOWN, 1, -1 do
				if cancelled() then
					break
				end
				progressDetail(string.format("Rate limited by Roblox: retrying %d material(s) in %d s", #retry, left))
				progressSet(done, #jobs, left + #queue * spacing)
				task.wait(1)
			end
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
			progressSet(done, #jobs, #queue * spacing)
		end
	end
	conn:Disconnect()
	log("Texture packs built for %d materials. Publish the place to keep them.", done)
end

-- Runs one toolbar action as a single undo step, with the progress window. fn may return a message to end with
-- (e.g. why it stopped early).
local function run(name, title, steps, fn)
	if busy then
		warn("[S2R] Already running")
		progressWidget.Enabled = true
		return
	end
	busy = true
	progressBegin(title, steps)
	local recording = ChangeHistoryService:TryBeginRecording(name)
	local ok, result = pcall(fn)
	if recording then
		ChangeHistoryService:FinishRecording(recording, Enum.FinishRecordingOperation.Commit)
	end
	busy = false
	if not ok then
		warn("[S2R] " .. name .. " failed: " .. tostring(result))
		progressEnd("Failed: " .. tostring(result), false)
	elseif cancelRequested then
		log("%s cancelled", name)
		progressEnd("Cancelled. What was finished is kept (Ctrl+Z undoes it).", false)
	elseif type(result) == "string" then
		progressEnd(result, false)
	else
		log("%s finished", name)
		progressEnd("Finished", true)
	end
end

-- Preview Textures (S2R_Texture) make world parts textured before the place is published. Once the MaterialVariant
-- texture packs are built they are no longer needed (and unions would drop them anyway).
local function removePreviewTextures()
	progressStep("Removing preview textures")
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

local FINALIZE_STEPS = { "Aligning the sun", "Resolving meshes", "Fixing collisions", "Building texture packs",
	"Removing preview textures", "Building unions" }

finalizeButton.Click:Connect(function()
	run("S2R Finalize Map", "Finalize Map", FINALIZE_STEPS, function()
		pcall(solveSun)
		resolveMeshes()
		if cancelled() then
			return
		end
		fixCollisions()
		if cancelled() then
			return
		end
		if game.PlaceId == 0 then
			warn("[S2R] This place is not published yet. Unions and material texture packs are skipped so the preview "
				.. "textures stay visible. Publish it (File > Publish to Roblox), then press Finalize Map again.")
			return "Meshes and collisions done. Publish the place (File > Publish to Roblox), then press Finalize Map again "
				.. "for texture packs and unions."
		end
		buildTexturePacks()
		if cancelled() then
			return
		end
		removePreviewTextures()
		buildUnions()
		if not cancelled() then
			workspace:SetAttribute("S2R_Finalized", true)
		end
	end)
end)

unionButton.Click:Connect(function()
	if game.PlaceId == 0 then
		warn("[S2R] Unions drop the preview textures and MaterialVariants only render in a published place. "
			.. "Publish first, then use Finalize Map.")
		return
	end
	run("S2R Build Unions", "Build Unions", { "Removing preview textures", "Building unions" }, function()
		removePreviewTextures()
		buildUnions()
	end)
end)

pbrButton.Click:Connect(function()
	run("S2R Apply PBR", "Apply PBR", { "Building texture packs" }, buildTexturePacks)
end)
