#!ra3luabridge

-- ============================================================
-- [RA3Revo] 己方电脑指挥官行为守护系统（纯行为逻辑，不改地形/不改刷兵）
--
-- 生效范围：严格仅针对非人类（AI）的 Player_1 ~ Player_8 槽位
--   使用 PLAYER_IS_HUMAN_OR_AI_PERSONALITY 判定，人类玩家完全不受影响。
--
-- 核心功能：
--   1. 修复开局优先级：第 25 帧（关系表就绪后）为所有己方 AI 恢复默认自动索敌
--   2. 前沿防送人头建造保护：
--      动态扫描存活的敌方对地防御塔，当己方 AI 把生产/经济/科技建筑或帝国展开蛋
--      放到敌方防御塔火力范围内（且比自家主基地更靠前）时，自动用 ObjectSetPosition
--      将其回拉到后方安全建造带；对应前线敌塔被拆后自动解禁，不影响后期推进。
--   3. 反囤兵 / 破除 PlyrCreeps 引擎盲区 / 建筑自堵脱困调度：
--      - 轮询追踪己方 AI 作战单位位置（每 8 帧扫 1 家，零帧率峰刺）
--      - 对在后方滞留发呆超过 ~13 秒且身边无敌军的单位，绕过 RA3 引擎硬编码跳过
--        PlyrCreeps 的限制，从 PlyrCreeps + PlyrCivilian 全敌军中选目标：
--        优先拦截逼近己方基地的敌军协助防守，其次向最近敌方前线猎杀/推进
--      - 对下令后仍连续 ~26 秒被自家建筑死卡原地的地面单位，轻移到建筑群外空地脱困
-- ============================================================

AICG_CFG = {
    maxPlayers          = 8,
    priorityFixFrame    = 25,     -- 第 25 帧恢复 AI 自动索敌（晚于关系脚本第 15 帧）
    towerRefreshFrames  = 150,    -- 每 10 秒刷新一次敌方对地防御塔缓存
    enemyRefreshFrames  = 60,     -- 每 4 秒刷新一次全局敌军缓存（含 PlyrCreeps + PlyrCivilian）
    buildTickGap        = 2,      -- 每 2 帧检查 1 家 AI 的前沿危险建筑
    unitTickGap         = 8,      -- 每 8 帧检查 1 家 AI 的囤积/卡死单位（每家约 4.3 秒一轮）
    cleanupInterval     = 600,    -- 每 40 秒清理已死亡单位的追踪条目

    -- 防御塔危险半径（含高地射程余量）
    longTowerRange      = 660,    -- 波能塔 / 天门神弓 / 巨炮 / 巡航导弹塔等远程塔
    normalTowerRange    = 520,    -- 常规对地防御塔
    safePullMargin      = 115,    -- 回拉至危险半径之外的额外安全距离
    buildingMinSpacing  = 95,     -- 回拉落点与己方已有建筑的最小间距
    maxRelocPerBuilding = 6,
    relocCooldownFrames = 30,

    -- 反囤兵与脱困参数
    moveThreshold       = 35,     -- 一轮检查内位移 <35 视为原地滞留
    combatNearDist      = 480,    -- 身边 480 内有敌军则视为正在交战，不打扰
    baseThreatDist      = 950,    -- 距任意己方 H 锚点 950 内的敌军视为基地威胁（优先协防）
    idleDispatchTicks   = 3,      -- 连续 3 轮（~13 秒）滞留 -> 触发主动调度
    idleUnstuckTicks    = 6,      -- 连续 6 轮（~26 秒）仍不动 -> 触发建筑脱困轻移
    maxDispatchPerTick  = 16,     -- 每家每轮最多调度 16 个单位（平滑无卡顿）
    maxUnstuckPerTick   = 6,      -- 每家每轮最多脱困 6 个卡死地面单位
    orderCooldownFrames = 90,     -- 同单位指令冷却 6 秒
    unstuckCooldown     = 300,    -- 同单位脱困冷却 20 秒
    trapStructRadius    = 190,    -- 周围 190 内存在己方建筑才判定为被建筑卡住
    mapMinCoord         = 120,
    mapMaxCoord         = 8380,
}

-- 远程对地防御塔名单（射程特别长，含高地加成）
AICG_LONG_TOWERS = {
    JapanBaseDefenseAdvanced             = 1,
    JapanBaseDefenseAdvanced_Enhanced    = 1,
    CelestialEnergyRailgunBase           = 1,
    CelestialEnergyRailgunBase_Enhanced  = 1,
    AlliedHeavyArtilleryDefenseBase      = 1,
    SovietDualPurposeCruiseMissileTurret = 1,
    AlliedBaseDefenseAdvanced            = 1,
    SovietBaseDefenseAdvanced            = 1,
    CelestialBaseDefenseAdvanced         = 1,
    CelestialBaseDefenseAdvanced_Enhanced = 1,
}

-- 所有敌方对地防御塔名单（不含纯防空塔与围墙）
AICG_GROUND_TOWER_LIST = {
    "JapanBaseDefense",
    "JapanBaseDefenseAdvanced",
    "JapanBaseDefenseAdvanced_Enhanced",
    "AlliedBaseDefense",
    "AlliedBaseDefenseAdvanced",
    "AlliedAegisLargeDefenseBase",
    "AlliedHeavyArtilleryDefenseBase",
    "SovietBaseDefenseGround",
    "SovietBaseDefenseAdvanced",
    "SovietDualPurposeCruiseMissileTurret",
    "CelestialLaserTower",
    "CelestialLaserTower_Enhanced",
    "CelestialBaseDefenseAdvanced",
    "CelestialBaseDefenseAdvanced_Enhanced",
    "CelestialEnergyRailgunBase",
    "CelestialEnergyRailgunBase_Enhanced",
    "CelestialEnergyGatlingTower",
    "CelestialEnergyGatlingTower_Enhanced",
}

-- 反囤兵排除名单（非作战单位/核心/采矿/展开蛋/锚点）
AICG_COMBAT_EXCLUDE_THINGS = {
    "SovietWeatherBalloon",
    "CelestialWhiteTigerQuantumMarker",
    "CelestialMiner", "CelestialMiner_AI", "CelestialMiner_Naval",
    "CelestialMiner_Naval_TiberiumField", "CelestialMiner_NoReplace", "CelestialMiner_TiberiumField",
    "AlliedMiner", "AlliedMiner_Naval", "SovietMiner", "SovietMiner_Naval", "JapanMiner", "JapanMiner_Naval",
    "CelestialMCV", "CelestialMCV_Air", "CelestialMCV_Enhanced", "CelestialMCV_Enhanced_Air",
    "CelestialMCV_Enhanced_Ground", "CelestialMCV_Enhanced_Naval", "CelestialMCV_Ground", "CelestialMCV_Naval",
    "JapanMCV", "JapanMCV_Enhanced", "JapanMCV_Enhanced_Naval", "JapanMCV_Naval",
    "SovietMCV", "SovietMCV_Enhanced", "SovietMCV_Enhanced_Naval", "SovietMCV_Naval",
    "AlliedMCV", "AlliedMCV_Enhanced", "AlliedMCV_Enhanced_Naval", "AlliedMCV_Naval",
    "JapanPowerPlantEgg", "JapanBarracksEgg", "JapanRefineryEgg", "JapanNavalYardEgg",
    "JapanWarFactoryEgg", "JapanTechStructureEgg", "JapanHighTechStructureEgg",
    "JapanNavalYardEgg_T3", "JapanWarFactoryEgg_T3", "JapanBarracksEgg_T3",
    "JapanFortressShipEgg", "JapanOmegaOblivionBombEgg", "JapanBaseDefenseEgg",
    "JapanPointShieldControlTowerEgg", "JapanBaseDefenseAdvancedEgg", "JapanBaseDefenseEgg_Enhanced",
    "AlliedOutpost", "SovietSurveyor", "CelestialOutpost",
}

-- 敌军扫描排除名单（无效目标/投射物/围墙/锚点）
AICG_ENEMY_EXCLUDE_THINGS = {
    "CelestialWallPiece", "CelestialWallSegmentPiece", "SovietWallPiece", "AlliedWallPiece", "JapanWallPiece",
    "OilDerrick", "OilDerrick_OnWater",
    "Celestial_Ship_Missile_Target", "Celestial_Ship_Missile_Target_New",
    "MagneticSatelliteEffectLvl1", "MagneticSatelliteEffectLvl2", "MagneticSatelliteEffectLvl3",
    "JapanFallingBalloonBomb", "JapanBalloonBombBalloon",
    "AlliedTimeBombLvl1", "AlliedTimeBombLvl2", "AlliedTimeBombLvl3",
    "CelestialFireWorkStrightProjectile_2024A",
    "SovietWeatherBalloon",
    "CelestialWhiteTigerQuantumMarker",
}

-- 帝国生产/经济建筑展开蛋（需要被前沿建筑保护）
AICG_PROTECT_EGG_LIST = {
    "JapanPowerPlantEgg", "JapanBarracksEgg", "JapanRefineryEgg",
    "JapanWarFactoryEgg", "JapanTechStructureEgg", "JapanHighTechStructureEgg",
    "JapanWarFactoryEgg_T3", "JapanBarracksEgg_T3", "JapanOmegaOblivionBombEgg",
}

-- 全局状态表
if g_AICG == nil then
    g_AICG = {
        frame = 0,
        priorityFixed = 0,
        isAI = {},
        homePos = {},
        relocInfo = {},
        unitTrack = {},

        towerCache = {},
        towerCount = 0,
        towerTimer = 999,

        enemyCache = {},
        enemyCount = 0,
        threatCache = {},
        threatCount = 0,
        enemyTimer = 999,

        buildTick = 0,
        buildPlayerIdx = 1,
        unitTick = 0,
        unitPlayerIdx = 1,
        cleanTick = 0,
    }
end

-- 过滤器初始化
if not g_AICG_FilterOwnStruct then
    g_AICG_FilterOwnStruct = CreateObjectFilter({
        Rule = "ANY",
        Relationship = "SAME_PLAYER",
        Include = "STRUCTURE",
    })
end

if not g_AICG_FilterOwnEggs then
    g_AICG_FilterOwnEggs = CreateObjectFilter({
        Rule = "ANY",
        Relationship = "SAME_PLAYER",
        IncludeThing = AICG_PROTECT_EGG_LIST,
    })
end

if not g_AICG_FilterOwnCombat then
    g_AICG_FilterOwnCombat = CreateObjectFilter({
        Rule = "ANY",
        Relationship = "SAME_PLAYER",
        Include = "CAN_ATTACK",
        Exclude = "STRUCTURE HARVESTER PROJECTILE",
        ExcludeThing = AICG_COMBAT_EXCLUDE_THINGS,
    })
end

if not g_AICG_FilterEnemyTowers then
    g_AICG_FilterEnemyTowers = CreateObjectFilter({
        Rule = "ANY",
        Relationship = "ENEMIES",
        Include = "STRUCTURE",
        IncludeThing = AICG_GROUND_TOWER_LIST,
    })
end

if not g_AICG_FilterAllEnemies then
    g_AICG_FilterAllEnemies = CreateObjectFilter({
        Rule = "ANY",
        Relationship = "ENEMIES",
        Include = "SELECTABLE",
        StatusBitFlagsExclude = "SUBMERGED",
        ExcludeThing = AICG_ENEMY_EXCLUDE_THINGS,
    })
end

-- ============================================================
-- 工具函数
-- ============================================================
AICG_Dist2D = function(x1, y1, x2, y2)
    local dx = x1 - x2
    local dy = y1 - y2
    return sqrt(dx * dx + dy * dy)
end

AICG_Clamp = function(v, lo, hi)
    if v < lo then return lo end
    if v > hi then return hi end
    return v
end

AICG_IsAIPlayer = function(pn)
    local cached = g_AICG.isAI[pn]
    if cached ~= nil then
        return cached == 1
    end
    local hUnit = nil
    if GetPlayerHUnit ~= nil then
        hUnit = GetPlayerHUnit(pn)
    end
    if hUnit == nil or ObjectIsAlive(hUnit) ~= 1 then
        return false
    end
    local isHuman = EvaluateCondition("PLAYER_IS_HUMAN_OR_AI_PERSONALITY", pn, "HUMAN")
    if isHuman then
        g_AICG.isAI[pn] = 0
        return false
    end
    -- 确认该槽位在场（拥有建筑或单位，排除空位）
    local hx, hy, hz = ObjectGetPosition(hUnit)
    if hx == nil then
        return false
    end
    local objs, cnt = ObjectFindObjects(hUnit, {
        X = hx, Y = hy, Z = hz,
        Radius = 50000,
        DistType = "EXTENTS_3D",
    }, g_AICG_FilterOwnStruct)
    if cnt ~= nil and cnt > 0 then
        g_AICG.isAI[pn] = 1
        return true
    end
    return false
end

AICG_GetHomePos = function(pn)
    local hp = g_AICG.homePos[pn]
    if hp ~= nil then
        return hp.x, hp.y, hp.z
    end
    local hUnit = nil
    if GetPlayerHUnit ~= nil then
        hUnit = GetPlayerHUnit(pn)
    end
    if hUnit == nil or ObjectIsAlive(hUnit) ~= 1 then
        return nil, nil, nil
    end
    local hx, hy, hz = ObjectGetPosition(hUnit)
    if hx == nil then
        return nil, nil, nil
    end
    g_AICG.homePos[pn] = { x = hx, y = hy, z = hz }
    return hx, hy, hz
end

-- 判断是否为需要保护的生产/经济/科技建筑（排除围墙、防御塔、主基地、船坞）
AICG_ShouldProtectBuilding = function(tpl)
    if type(tpl) ~= "string" then
        return false
    end
    if strfind(tpl, "Wall") ~= nil then return false end
    if strfind(tpl, "Defense") ~= nil then return false end
    if strfind(tpl, "Tower") ~= nil then return false end
    if strfind(tpl, "Turret") ~= nil then return false end
    if strfind(tpl, "ConstructionYard") ~= nil then return false end
    if strfind(tpl, "NavalYard") ~= nil then return false end
    if strfind(tpl, "Barracks") ~= nil then return true end
    if strfind(tpl, "WarFactory") ~= nil then return true end
    if strfind(tpl, "Airfield") ~= nil then return true end
    if strfind(tpl, "PowerPlant") ~= nil then return true end
    if strfind(tpl, "Refinery") ~= nil then return true end
    if strfind(tpl, "Tech") ~= nil then return true end
    if strfind(tpl, "SuperWeapon") ~= nil then return true end
    if strfind(tpl, "Battery") ~= nil then return true end
    if strfind(tpl, "Outpost") ~= nil then return true end
    return false
end

-- 判断是否允许做地面脱困轻移（严格排除空军与海军，防止把船挪到陆地或把飞机拉到地面）
AICG_CanGroundUnstuck = function(tpl)
    if type(tpl) ~= "string" then
        return false
    end
    if strfind(tpl, "Aircraft") ~= nil then return false end
    if strfind(tpl, "Bomber") ~= nil then return false end
    if strfind(tpl, "Fighter") ~= nil then return false end
    if strfind(tpl, "Interceptor") ~= nil then return false end
    if strfind(tpl, "Gunship") ~= nil then return false end
    if strfind(tpl, "Helicopter") ~= nil then return false end
    if strfind(tpl, "Drone") ~= nil then return false end
    if strfind(tpl, "Ship") ~= nil then return false end
    if strfind(tpl, "Sub") ~= nil then return false end
    if strfind(tpl, "Naval") ~= nil then return false end
    if strfind(tpl, "Carrier") ~= nil then return false end
    if strfind(tpl, "Boat") ~= nil then return false end
    if strfind(tpl, "Dolphin") ~= nil then return false end
    return true
end

-- 找一个存活的己方 H 单位用于全局敌军扫描
AICG_GetAnyAlliedAnchor = function()
    if GetPlayerHUnit == nil then return nil end
    local pi = 1
    while pi <= AICG_CFG.maxPlayers do
        local hu = GetPlayerHUnit("Player_" .. tostring(pi))
        if hu ~= nil and ObjectIsAlive(hu) == 1 then
            return hu
        end
        pi = pi + 1
    end
    return nil
end

-- ============================================================
-- 一、共享缓存刷新（敌方对地防御塔 + 全敌军含 PlyrCreeps/PlyrCivilian）
-- ============================================================
AICG_RefreshEnemyTowers = function()
    local anchor = AICG_GetAnyAlliedAnchor()
    if anchor == nil then
        g_AICG.towerCache = {}
        g_AICG.towerCount = 0
        return
    end
    local ax, ay, az = ObjectGetPosition(anchor)
    if ax == nil then return end

    local towers, cnt = ObjectFindObjects(anchor, {
        X = ax, Y = ay, Z = az,
        Radius = 50000,
        DistType = "EXTENTS_3D",
    }, g_AICG_FilterEnemyTowers)

    local list = {}
    local n = 0
    if cnt ~= nil and cnt > 0 then
        local i = 1
        while i <= cnt do
            local t = towers[i]
            if t ~= nil and ObjectIsAlive(t) == 1 then
                local tx, ty, tz = ObjectGetPosition(t)
                if tx ~= nil then
                    local tpl = ObjectTemplateName(t)
                    local rng = AICG_CFG.normalTowerRange
                    if tpl ~= nil and AICG_LONG_TOWERS[tpl] == 1 then
                        rng = AICG_CFG.longTowerRange
                    end
                    n = n + 1
                    list[n] = { obj = t, x = tx, y = ty, range = rng }
                end
            end
            i = i + 1
        end
    end
    g_AICG.towerCache = list
    g_AICG.towerCount = n
end

AICG_RefreshAllEnemies = function()
    local anchor = AICG_GetAnyAlliedAnchor()
    if anchor == nil then
        g_AICG.enemyCache = {}
        g_AICG.enemyCount = 0
        g_AICG.threatCache = {}
        g_AICG.threatCount = 0
        return
    end
    local ax, ay, az = ObjectGetPosition(anchor)
    if ax == nil then return end

    -- 收集所有己方基地锚点坐标，用于识别“正在逼近己方基地的敌军”
    local bases = {}
    local baseCnt = 0
    local pi = 1
    while pi <= AICG_CFG.maxPlayers do
        local hu = GetPlayerHUnit("Player_" .. tostring(pi))
        if hu ~= nil and ObjectIsAlive(hu) == 1 then
            local bx, by, bz = ObjectGetPosition(hu)
            if bx ~= nil then
                baseCnt = baseCnt + 1
                bases[baseCnt] = { x = bx, y = by }
            end
        end
        pi = pi + 1
    end

    local enemies, cnt = ObjectFindObjects(anchor, {
        X = ax, Y = ay, Z = az,
        Radius = 50000,
        DistType = "EXTENTS_3D",
    }, g_AICG_FilterAllEnemies)

    local eList = {}
    local eCnt = 0
    local tList = {}
    local tCnt = 0
    local threatDist = AICG_CFG.baseThreatDist

    if cnt ~= nil and cnt > 0 then
        -- 采样步长：当全图敌人超过 160 个时均匀抽样（既覆盖全图又不拖慢查找）
        local step = 1
        if cnt > 160 then
            step = floor(cnt / 120)
            if step < 1 then step = 1 end
        end
        local i = 1
        while i <= cnt do
            local e = enemies[i]
            if e ~= nil and ObjectIsAlive(e) == 1 then
                local ex, ey, ez = ObjectGetPosition(e)
                if ex ~= nil then
                    -- 检查是否威胁己方基地（所有敌人逐个检查，不漏威胁）
                    local isThreat = 0
                    local bi = 1
                    while bi <= baseCnt do
                        if AICG_Dist2D(ex, ey, bases[bi].x, bases[bi].y) < threatDist then
                            isThreat = 1
                            break
                        end
                        bi = bi + 1
                    end
                    if isThreat == 1 and tCnt < 40 then
                        tCnt = tCnt + 1
                        tList[tCnt] = { obj = e, x = ex, y = ey }
                    end
                    if mod(i - 1, step) == 0 and eCnt < 160 then
                        eCnt = eCnt + 1
                        eList[eCnt] = { obj = e, x = ex, y = ey }
                    end
                end
            end
            i = i + 1
        end
    end

    g_AICG.enemyCache = eList
    g_AICG.enemyCount = eCnt
    g_AICG.threatCache = tList
    g_AICG.threatCount = tCnt
end

-- ============================================================
-- 二、前沿防送人头建造保护
-- ============================================================
AICG_PointInTowerDanger = function(px, py, extraMargin)
    local towers = g_AICG.towerCache
    local tc = g_AICG.towerCount
    local i = 1
    while i <= tc do
        local t = towers[i]
        if t.obj ~= nil and ObjectIsAlive(t.obj) == 1 then
            if AICG_Dist2D(px, py, t.x, t.y) < (t.range + extraMargin) then
                return t
            end
        end
        i = i + 1
    end
    return nil
end

AICG_OverlapsStruct = function(px, py, structs, sc, selfObj, minDist)
    local i = 1
    while i <= sc do
        local s = structs[i]
        if s ~= nil and s ~= selfObj and ObjectIsAlive(s) == 1 then
            local sx, sy, sz = ObjectGetPosition(s)
            if sx ~= nil and AICG_Dist2D(px, py, sx, sy) < minDist then
                return true
            end
        end
        i = i + 1
    end
    return false
end

AICG_TryPullBuildingSafe = function(b, bx, by, bz, homeX, homeY, threatTower, structs, sc)
    local oid = ObjectGetId(b)
    if oid == nil then return end
    local rec = g_AICG.relocInfo[oid]
    if rec == nil then
        rec = { count = 0, lastFrame = -99999 }
        g_AICG.relocInfo[oid] = rec
    end
    if rec.count >= AICG_CFG.maxRelocPerBuilding then
        return
    end
    if g_AICG.frame - rec.lastFrame < AICG_CFG.relocCooldownFrames then
        return
    end

    -- 只在该建筑比己方主基地更靠近敌方防御塔时才往回拉
    local distHome = AICG_Dist2D(homeX, homeY, threatTower.x, threatTower.y)
    local distBld = AICG_Dist2D(bx, by, threatTower.x, threatTower.y)
    if distHome <= distBld + 60 then
        return
    end

    -- 计算从危险防御塔指向基地方向的安全拉回基点
    local vx = homeX - threatTower.x
    local vy = homeY - threatTower.y
    local vlen = sqrt(vx * vx + vy * vy)
    if vlen < 1 then
        vx = 0
        vy = -1
    else
        vx = vx / vlen
        vy = vy / vlen
    end

    local safeDist = threatTower.range + AICG_CFG.safePullMargin
    local baseX = threatTower.x + vx * safeDist
    local baseY = threatTower.y + vy * safeDist
    -- X 轴稍微向建筑原 X 与基地 X 之间折中，避免挤到隔壁友军地盘
    baseX = bx * 0.55 + homeX * 0.45

    local offsets = {
        { 0, 0 },
        { -110, 0 }, { 110, 0 },
        { 0, -110 }, { -110, -110 }, { 110, -110 },
        { -210, 0 }, { 210, 0 }, { 0, -200 },
        { -180, -160 }, { 180, -160 },
    }
    local bestX = nil
    local bestY = nil
    local oi = 1
    local on = getn(offsets)
    while oi <= on do
        local cx = AICG_Clamp(baseX + offsets[oi][1], AICG_CFG.mapMinCoord, AICG_CFG.mapMaxCoord)
        local cy = AICG_Clamp(baseY + offsets[oi][2], AICG_CFG.mapMinCoord, AICG_CFG.mapMaxCoord)
        if AICG_PointInTowerDanger(cx, cy, 35) == nil then
            if not AICG_OverlapsStruct(cx, cy, structs, sc, b, AICG_CFG.buildingMinSpacing) then
                bestX = cx
                bestY = cy
                break
            end
        end
        oi = oi + 1
    end

    if bestX ~= nil and bestY ~= nil then
        ObjectSetPosition(b, bestX, bestY, bz)
        rec.count = rec.count + 1
        rec.lastFrame = g_AICG.frame
    end
end

AICG_CheckBuildingsForPlayer = function(pn)
    if g_AICG.towerCount <= 0 then return end
    if not AICG_IsAIPlayer(pn) then return end
    local homeX, homeY, homeZ = AICG_GetHomePos(pn)
    if homeX == nil then return end
    local hUnit = GetPlayerHUnit(pn)
    if hUnit == nil or ObjectIsAlive(hUnit) ~= 1 then return end

    local area = { X = homeX, Y = homeY, Z = homeZ, Radius = 50000, DistType = "EXTENTS_3D" }
    local structs, sc = ObjectFindObjects(hUnit, area, g_AICG_FilterOwnStruct)
    if sc ~= nil and sc > 0 then
        local i = 1
        while i <= sc do
            local s = structs[i]
            if s ~= nil and ObjectIsAlive(s) == 1 then
                local tpl = ObjectTemplateName(s)
                if AICG_ShouldProtectBuilding(tpl) then
                    local sx, sy, sz = ObjectGetPosition(s)
                    if sx ~= nil then
                        local danger = AICG_PointInTowerDanger(sx, sy, 0)
                        if danger ~= nil then
                            AICG_TryPullBuildingSafe(s, sx, sy, sz, homeX, homeY, danger, structs, sc)
                        end
                    end
                end
            end
            i = i + 1
        end
    end

    -- 同样保护帝国尚未展开的建筑纳米核心蛋
    local eggs, ec = ObjectFindObjects(hUnit, area, g_AICG_FilterOwnEggs)
    if ec ~= nil and ec > 0 then
        local j = 1
        while j <= ec do
            local e = eggs[j]
            if e ~= nil and ObjectIsAlive(e) == 1 then
                local ex, ey, ez = ObjectGetPosition(e)
                if ex ~= nil then
                    local danger = AICG_PointInTowerDanger(ex, ey, 20)
                    if danger ~= nil then
                        AICG_TryPullBuildingSafe(e, ex, ey, ez, homeX, homeY, danger, structs or {}, sc or 0)
                    end
                end
            end
            j = j + 1
        end
    end
end

-- ============================================================
-- 三、反囤兵 / 破除 PlyrCreeps 盲区 / 建筑卡死脱困调度
-- ============================================================
AICG_FindClosestInList = function(ux, uy, list, cnt)
    local bestObj = nil
    local bestDist = 999999999
    local i = 1
    while i <= cnt do
        local item = list[i]
        if item.obj ~= nil and ObjectIsAlive(item.obj) == 1 then
            local d = AICG_Dist2D(ux, uy, item.x, item.y)
            if d < bestDist then
                bestDist = d
                bestObj = item.obj
            end
        end
        i = i + 1
    end
    return bestObj, bestDist
end

AICG_TryUnstuckGroundUnit = function(u, ux, uy, uz, homeX, homeY, targetObj, structs, sc)
    -- 仅当单位附近存在己方建筑（确实被基地建筑卡住）时执行轻移脱困
    local nearStruct = false
    local i = 1
    while i <= sc do
        local s = structs[i]
        if s ~= nil and ObjectIsAlive(s) == 1 then
            local sx, sy, sz = ObjectGetPosition(s)
            if sx ~= nil and AICG_Dist2D(ux, uy, sx, sy) < AICG_CFG.trapStructRadius then
                nearStruct = true
                break
            end
        end
        i = i + 1
    end
    if not nearStruct then
        return false
    end

    local tx, ty, tz = nil, nil, nil
    if targetObj ~= nil and ObjectIsAlive(targetObj) == 1 then
        tx, ty, tz = ObjectGetPosition(targetObj)
    end
    local dirX = 0
    local dirY = 1
    if tx ~= nil then
        local dx = tx - ux
        local dy = ty - uy
        local dl = sqrt(dx * dx + dy * dy)
        if dl > 1 then
            dirX = dx / dl
            dirY = dy / dl
        end
    end

    local baseAng = atan2(dirY, dirX)
    -- 注意：RA3 Lua 4.0 中 atan2 / cos / sin 全部使用角度制（Degrees）
    local angleDegs = { 0, 35, -35, 70, -70, 110, -110, 180 }
    local dists = { 180, 270 }
    local di = 1
    while di <= 2 do
        local radDist = dists[di]
        local ai = 1
        while ai <= 8 do
            local ang = baseAng + angleDegs[ai]
            local cx = AICG_Clamp(ux + cos(ang) * radDist, AICG_CFG.mapMinCoord, AICG_CFG.mapMaxCoord)
            local cy = AICG_Clamp(uy + sin(ang) * radDist, AICG_CFG.mapMinCoord, AICG_CFG.mapMaxCoord)
            if AICG_PointInTowerDanger(cx, cy, 30) == nil then
                if not AICG_OverlapsStruct(cx, cy, structs, sc, nil, 90) then
                    ObjectSetPosition(u, cx, cy, uz)
                    return true
                end
            end
            ai = ai + 1
        end
        di = di + 1
    end
    return false
end

AICG_CheckUnitsForPlayer = function(pn)
    if not AICG_IsAIPlayer(pn) then return end
    if g_AICG.enemyCount <= 0 and g_AICG.threatCount <= 0 then return end
    local homeX, homeY, homeZ = AICG_GetHomePos(pn)
    if homeX == nil then return end
    local hUnit = GetPlayerHUnit(pn)
    if hUnit == nil or ObjectIsAlive(hUnit) ~= 1 then return end

    local area = { X = homeX, Y = homeY, Z = homeZ, Radius = 50000, DistType = "EXTENTS_3D" }
    local units, uc = ObjectFindObjects(hUnit, area, g_AICG_FilterOwnCombat)
    if uc == nil or uc <= 0 then return end

    local structs = nil
    local sc = 0
    local dispatched = 0
    local unstuckCnt = 0
    local now = g_AICG.frame
    local track = g_AICG.unitTrack

    local i = 1
    while i <= uc do
        local u = units[i]
        if u ~= nil and ObjectIsAlive(u) == 1 then
            local oid = ObjectGetId(u)
            local ux, uy, uz = ObjectGetPosition(u)
            if oid ~= nil and ux ~= nil then
                local rec = track[oid]
                if rec == nil then
                    track[oid] = {
                        x = ux, y = uy,
                        idleTicks = 0,
                        lastOrderFrame = -99999,
                        lastUnstuckFrame = -99999,
                        lastSeen = now,
                    }
                else
                    rec.lastSeen = now
                    local moved = AICG_Dist2D(ux, uy, rec.x, rec.y)
                    if moved >= AICG_CFG.moveThreshold then
                        rec.x = ux
                        rec.y = uy
                        rec.idleTicks = 0
                    else
                        -- 先检查是否已在交火距离内
                        local nearEnemy, nearDist = AICG_FindClosestInList(ux, uy, g_AICG.threatCache, g_AICG.threatCount)
                        if nearEnemy == nil or nearDist > AICG_CFG.combatNearDist then
                            local nearAny, nearAnyDist = AICG_FindClosestInList(ux, uy, g_AICG.enemyCache, g_AICG.enemyCount)
                            if nearAny ~= nil and nearAnyDist < nearDist then
                                nearEnemy = nearAny
                                nearDist = nearAnyDist
                            end
                        end

                        if nearDist <= AICG_CFG.combatNearDist then
                            rec.idleTicks = 0
                        else
                            rec.idleTicks = rec.idleTicks + 1

                            -- 优先选威胁己方基地的敌军，其次选最近敌军（覆盖 PlyrCreeps + PlyrCivilian）
                            local targetObj = nil
                            if g_AICG.threatCount > 0 then
                                local tObj, tDist = AICG_FindClosestInList(ux, uy, g_AICG.threatCache, g_AICG.threatCount)
                                if tObj ~= nil and tDist < 2600 then
                                    targetObj = tObj
                                end
                            end
                            if targetObj == nil then
                                targetObj = nearEnemy
                            end

                            -- 阶段 2：长期原地卡死 -> 仅对地面单位尝试轻移脱困
                            if rec.idleTicks >= AICG_CFG.idleUnstuckTicks
                               and unstuckCnt < AICG_CFG.maxUnstuckPerTick
                               and (now - rec.lastUnstuckFrame) >= AICG_CFG.unstuckCooldown
                            then
                                local tpl = ObjectTemplateName(u)
                                if AICG_CanGroundUnstuck(tpl) then
                                    if structs == nil then
                                        structs, sc = ObjectFindObjects(hUnit, area, g_AICG_FilterOwnStruct)
                                        if sc == nil then sc = 0 end
                                    end
                                    if AICG_TryUnstuckGroundUnit(u, ux, uy, uz, homeX, homeY, targetObj, structs or {}, sc) then
                                        rec.lastUnstuckFrame = now
                                        rec.idleTicks = AICG_CFG.idleDispatchTicks
                                        local nx, ny, nz = ObjectGetPosition(u)
                                        if nx ~= nil then
                                            rec.x = nx
                                            rec.y = ny
                                        end
                                        unstuckCnt = unstuckCnt + 1
                                        ExecuteAction("NAMED_HUNT", u)
                                        rec.lastOrderFrame = now
                                    end
                                end
                            end

                            -- 阶段 1：反囤兵主动调度
                            if rec.idleTicks >= AICG_CFG.idleDispatchTicks
                               and dispatched < AICG_CFG.maxDispatchPerTick
                               and (now - rec.lastOrderFrame) >= AICG_CFG.orderCooldownFrames
                            then
                                if targetObj ~= nil and ObjectIsAlive(targetObj) == 1 and mod(rec.idleTicks, 2) == 0 then
                                    ExecuteAction("NAMED_ATTACK_NAMED", u, targetObj)
                                else
                                    ExecuteAction("NAMED_HUNT", u)
                                end
                                rec.lastOrderFrame = now
                                dispatched = dispatched + 1
                            end
                        end
                    end
                end
            end
        end
        i = i + 1
    end
end

-- 定期清理已死亡单位的追踪记录，防止长局内存增长
AICG_CleanupTrack = function()
    local cutoff = g_AICG.frame - 450
    local track = g_AICG.unitTrack
    local deadKeys = {}
    local dn = 0
    local k, v = next(track, nil)
    while k ~= nil do
        if v == nil or v.lastSeen < cutoff then
            dn = dn + 1
            deadKeys[dn] = k
        end
        k, v = next(track, k)
    end
    local i = 1
    while i <= dn do
        track[deadKeys[i]] = nil
        i = i + 1
    end
end

-- ============================================================
-- 四、主帧钩子
-- ============================================================
OnEveryFrame_AICommanderGuard = function()
    local st = g_AICG
    st.frame = st.frame + 1

    -- 1. 第 25 帧恢复所有非人类己方 AI 的默认自动索敌方案（修正 AI优先索敌 设为 0 的问题）
    if st.priorityFixed == 0 and st.frame >= AICG_CFG.priorityFixFrame then
        st.priorityFixed = 1
        local pi = 1
        while pi <= AICG_CFG.maxPlayers do
            local pn = "Player_" .. tostring(pi)
            local isHuman = EvaluateCondition("PLAYER_IS_HUMAN_OR_AI_PERSONALITY", pn, "HUMAN")
            if not isHuman then
                ExecuteAction("SKIRMISH_AI_USE_DEFAULT_AUTOMATIC_ENEMY_PLAYER_PRIORITY_SCHEME", pn)
            end
            pi = pi + 1
        end
        exPrintln("[AI指挥官守护] 已为己方 AI 恢复默认自动索敌，并启动前沿建造保护与反囤兵调度")
    end

    if st.frame < AICG_CFG.priorityFixFrame + 5 then
        return
    end

    -- 2. 刷新共享缓存（错峰，不同帧刷新）
    st.towerTimer = st.towerTimer + 1
    if st.towerTimer >= AICG_CFG.towerRefreshFrames then
        st.towerTimer = 0
        AICG_RefreshEnemyTowers()
        return
    end

    st.enemyTimer = st.enemyTimer + 1
    if st.enemyTimer >= AICG_CFG.enemyRefreshFrames then
        st.enemyTimer = 0
        AICG_RefreshAllEnemies()
        return
    end

    -- 3. 前沿防送人头建筑检查（每 2 帧轮询 1 家 AI）
    st.buildTick = st.buildTick + 1
    if st.buildTick >= AICG_CFG.buildTickGap then
        st.buildTick = 0
        local pn = "Player_" .. tostring(st.buildPlayerIdx)
        st.buildPlayerIdx = st.buildPlayerIdx + 1
        if st.buildPlayerIdx > AICG_CFG.maxPlayers then
            st.buildPlayerIdx = 1
        end
        AICG_CheckBuildingsForPlayer(pn)
    end

    -- 4. 反囤兵 + 破除 PlyrCreeps 盲区 + 建筑脱困调度（每 8 帧轮询 1 家 AI）
    st.unitTick = st.unitTick + 1
    if st.unitTick >= AICG_CFG.unitTickGap then
        st.unitTick = 0
        local pn = "Player_" .. tostring(st.unitPlayerIdx)
        st.unitPlayerIdx = st.unitPlayerIdx + 1
        if st.unitPlayerIdx > AICG_CFG.maxPlayers then
            st.unitPlayerIdx = 1
        end
        AICG_CheckUnitsForPlayer(pn)
    end

    -- 5. 定期清理死亡单位追踪表
    st.cleanTick = st.cleanTick + 1
    if st.cleanTick >= AICG_CFG.cleanupInterval then
        st.cleanTick = 0
        AICG_CleanupTrack()
    end
end

if g_AICG_Hooked ~= 1 then
    g_AICG_Hooked = 1
    if RegisterFrameHook ~= nil then
        RegisterFrameHook(OnEveryFrame_AICommanderGuard, "AI指挥官守护")
    else
        if g_PendingFrameHooks == nil then g_PendingFrameHooks = {} end
        g_PendingFrameHooks[getn(g_PendingFrameHooks) + 1] = OnEveryFrame_AICommanderGuard
    end
end

exPrintln("[AI指挥官守护] 脚本已加载")
