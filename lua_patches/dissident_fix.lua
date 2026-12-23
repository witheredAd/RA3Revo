-- ============================================================
-- [RA3Revo Fix] 全场大乱斗（RunEffect_Dissident）纯实现层优化（不改卡牌原本行为）
--   保持“全图敌军互殴 15 秒”完整效果不变（不砍人数上限、不改冷却替换成别的效果）：
--   1. 过滤器增加 CAN_ATTACK：跳过 424+ 座无武装生产/经济/科技建筑（挂了也不能开火，纯浪费）
--      保留全部可攻击敌军单位与敌方防御塔
--   2. 分片错峰施加：每 2 帧处理 40 个单位（与同文件 HuanYuFlushPendingBuffs 同思路），
--      把单帧 1,000+ 次 ExecuteAction 与瞬时 O(N^2) 索敌/开火峰刺平滑摊开到 ~1 秒内
--   3. 幂等合并与短去重：队列未派完时直接续期不重复扫全图；45 帧（3 秒）内刚挂过
--      EMOTION_DISSIDENT 的单位跳过冗余调用（防止无限非概率/命运重演连触反复轰炸）
-- ============================================================
HUANYU_DISSIDENT_BATCH_SIZE = 40
HUANYU_DISSIDENT_BATCH_GAP = 2
HUANYU_DISSIDENT_DEDUP_FRAMES = 45
HUANYU_DISSIDENT_DURATION = 15

if g_HuanYuDissidentState == nil then
    g_HuanYuDissidentState = {
        queue = {},
        queueCount = 0,
        nextIdx = 1,
        tickCounter = 0,
        appliedFrame = {},
        cleanCounter = 0,
    }
end

if not g_Filter_DissidentCombatEnemy then
    g_Filter_DissidentCombatEnemy = CreateObjectFilter({
        Rule = "ANY",
        Relationship = "ENEMIES",
        Include = "CAN_ATTACK",
        Exclude = "PROJECTILE",
        StatusBitFlagsExclude = "SUBMERGED",
        ExcludeThing = Turret_ExcludeThings,
    })
end

OnEveryFrame_HuanYuDissident = function()
    local st = g_HuanYuDissidentState
    if st == nil then
        return
    end

    local nowFrame = 0
    if g_FrameCount ~= nil then
        nowFrame = g_FrameCount
    end

    -- 定期清理过期去重记录，防止长局表增长
    st.cleanCounter = st.cleanCounter + 1
    if st.cleanCounter >= 450 then
        st.cleanCounter = 0
        local cutoff = nowFrame - 300
        local dead = {}
        local dn = 0
        local k, v = next(st.appliedFrame, nil)
        while k ~= nil do
            if v == nil or v < cutoff then
                dn = dn + 1
                dead[dn] = k
            end
            k, v = next(st.appliedFrame, k)
        end
        local di = 1
        while di <= dn do
            st.appliedFrame[dead[di]] = nil
            di = di + 1
        end
    end

    if st.queueCount <= 0 then
        return
    end

    st.tickCounter = st.tickCounter + 1
    if st.tickCounter < HUANYU_DISSIDENT_BATCH_GAP then
        return
    end
    st.tickCounter = 0

    local processed = 0
    local i = st.nextIdx
    while i <= st.queueCount and processed < HUANYU_DISSIDENT_BATCH_SIZE do
        local u = st.queue[i]
        st.queue[i] = nil
        if u ~= nil and ObjectIsAlive(u) == 1 then
            local oid = ObjectGetId(u)
            local lastF = nil
            if oid ~= nil then
                lastF = st.appliedFrame[oid]
            end
            if lastF == nil or (nowFrame - lastF) >= HUANYU_DISSIDENT_DEDUP_FRAMES then
                ExecuteAction("UNIT_SET_MODELCONDITION_GENERIC", u, "EMOTION_DISSIDENT", HUANYU_DISSIDENT_DURATION)
                if oid ~= nil then
                    st.appliedFrame[oid] = nowFrame
                end
                processed = processed + 1
            end
        end
        i = i + 1
    end

    st.nextIdx = i
    if st.nextIdx > st.queueCount then
        st.queue = {}
        st.queueCount = 0
        st.nextIdx = 1
    end
end

if g_HuanYuDissidentHooked ~= 1 then
    g_HuanYuDissidentHooked = 1
    if RegisterFrameHook ~= nil then
        RegisterFrameHook(OnEveryFrame_HuanYuDissident, "欢愉全场大乱斗分片")
    else
        if g_PendingFrameHooks == nil then g_PendingFrameHooks = {} end
        g_PendingFrameHooks[getn(g_PendingFrameHooks) + 1] = OnEveryFrame_HuanYuDissident
    end
end

RunEffect_Dissident = function(playerName, data)
    local st = g_HuanYuDissidentState
    -- 若上一轮分片队列仍在施加中，直接合并，不再重复全图扫描
    if st ~= nil and st.queueCount > 0 and st.nextIdx <= st.queueCount then
        return
    end
    local hUnit = GetPlayerHUnit(playerName)
    if hUnit == nil or ObjectIsAlive(hUnit) ~= 1 then
        return
    end
    local hx, hy, hz = ObjectGetPosition(hUnit)
    if hx == nil then
        return
    end
    local enemies, enemyCount = ObjectFindObjects(hUnit, {
        X = hx, Y = hy, Z = hz,
        Radius = 50000,
        DistType = "EXTENTS_3D",
    }, g_Filter_DissidentCombatEnemy)
    if enemyCount == nil or enemyCount <= 0 then
        return
    end
    local list = {}
    local n = 0
    local i = 1
    while i <= enemyCount do
        local u = enemies[i]
        if u ~= nil and ObjectIsAlive(u) == 1 then
            n = n + 1
            list[n] = u
        end
        i = i + 1
    end
    if n <= 0 then
        return
    end
    st.queue = list
    st.queueCount = n
    st.nextIdx = 1
    st.tickCounter = HUANYU_DISSIDENT_BATCH_GAP
end
