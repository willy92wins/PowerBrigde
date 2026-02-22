// =========================================================
// LF_PowerGrid - NetworkManager (v0.7.11)
//
// Server singleton: validation, wire storage, propagation.
//
// Wire storage:
//   - LFPG sources (LF_TestGenerator): wires stored ON the object
//   - Vanilla sources (PowerGenerator etc): wires stored centrally
//     in m_VanillaWires keyed by position-based device ID ("vp:TYPE:QX:QY:QZ")
//
// Reverse index: m_ReverseIdx maps "targetId|port" -> wire count
//   Updated incrementally on add/remove. Full rebuild on self-heal.
//
// Player quota: m_WiresByPlayer[pid] -> wire count (incremental O(1))
//
// Propagation dedup: m_PropagateQueued prevents duplicate CallLater
//   for the same sourceDeviceId within the same frame batch.
//
// Vanilla wire persistence: saved/loaded via profile JSON.
//   Position-based IDs survive server restarts. After restart,
//   devices are re-resolved by spatial scan and auto-registered.
//
// Propagation reads from BOTH stores.
// =========================================================

class LFPG_NetworkManager
{
    protected static ref LFPG_NetworkManager s_Instance;

    // For turning off stale consumers when topology changes
    protected ref map<string, ref array<string>> m_LastReachableBySource;

    // Per-player anti-spam
    protected ref map<string, ref LFPG_RateLimiter> m_RateByPlayer;

    // Central wire storage for vanilla sources (keyed by position-based device ID)
    protected ref map<string, ref array<ref LFPG_WireData>> m_VanillaWires;

    // Reverse index: "targetDeviceId|targetPort" -> number of wires targeting it
    // Updated incrementally via ReverseIdxAdd/Remove. Full rebuild on self-heal.
    protected ref map<string, int> m_ReverseIdx;

    // Reverse owner map: "targetDeviceId|targetPort" -> array of ownerDeviceIds
    // Enables directed removal without full device scan.
    protected ref map<string, ref array<string>> m_ReverseOwners;

    // Propagation deduplication: prevents duplicate CallLater for same source.
    // Cleared after PropagateFrom executes.
    protected ref map<string, bool> m_PropagateQueued;

    // Per-player wire count (incremental O(1) quota check)
    // Updated on add/remove/cut. Full recount on self-heal.
    protected ref map<string, int> m_WiresByPlayer;

    // Coalesced self-heal scheduling
    protected bool m_SelfHealQueued = false;

    // v0.7.4: deferred vanilla wire persistence.
    // MarkVanillaDirty() sets flag; FlushVanillaIfDirty() writes to disk.
    // Periodic timer (LFPG_VANILLA_FLUSH_S) flushes automatically.
    // Eliminates synchronous I/O on every wire mutation.
    protected bool m_VanillaDirty = false;

    // v0.7.16 H6: Version guard — track loaded schema version.
    // If file was saved by a newer mod version, block saves to prevent data loss.
    protected int m_VanillaLoadedVer = 0;
    protected bool m_VanillaReadOnly = false;

    // Cached valid device IDs for PruneMissingTargets (built once per self-heal cycle)
    protected ref map<string, bool> m_CachedValidIds;

    // Vanilla wire persistence path
    protected static const string VANILLA_WIRES_DIR  = "$profile:LF_PowerGrid";
    protected static const string VANILLA_WIRES_FILE = "$profile:LF_PowerGrid\\vanilla_wires.json";

    // Rate limiter stale threshold: entries idle for > 10 minutes are purged
    protected static const float RATE_LIMITER_STALE_SEC = 600.0;

    protected ref map<string, EntityAI> m_PendingBroadcastLFPG;
    protected ref map<string, EntityAI> m_PendingBroadcastVanilla;

    void LFPG_NetworkManager()
    {
        m_LastReachableBySource = new map<string, ref array<string>>;
        m_RateByPlayer = new map<string, ref LFPG_RateLimiter>;
        m_VanillaWires = new map<string, ref array<ref LFPG_WireData>>;
        m_ReverseIdx = new map<string, int>;
        m_ReverseOwners = new map<string, ref array<string>>;
        m_PropagateQueued = new map<string, bool>;
        m_WiresByPlayer = new map<string, int>;
        m_PendingBroadcastLFPG = new map<string, EntityAI>;
        m_PendingBroadcastVanilla = new map<string, EntityAI>;

        #ifdef SERVER
        LFPG_Util.Info("NetworkManager init (server).");
        LoadVanillaWires();
        GetGame().GetCallQueue(CALL_CATEGORY_SYSTEM).CallLater(ValidateAllWiresAndPropagate, 5000, false);
        // Periodic rate limiter cleanup (every 5 minutes)
        GetGame().GetCallQueue(CALL_CATEGORY_SYSTEM).CallLater(PurgeStaleRateLimiters, 300000, true);
        // v0.7.4: periodic vanilla wire flush (deferred persistence)
        int flushMs = (int)(LFPG_VANILLA_FLUSH_S * 1000.0);
        GetGame().GetCallQueue(CALL_CATEGORY_SYSTEM).CallLater(FlushVanillaIfDirty, flushMs, true);
        #endif
    }

    static LFPG_NetworkManager Get()
    {
        if (!s_Instance)
            s_Instance = new LFPG_NetworkManager();
        return s_Instance;
    }

    // ===========================
    // Rate limit
    // ===========================
    bool AllowPlayerAction(PlayerIdentity ident)
    {
        if (!ident) return false;

        string pid = ident.GetPlainId();
        LFPG_ServerSettings st = LFPG_Settings.Get();
        float now = GetGame().GetTime() * 0.001;

        ref LFPG_RateLimiter rl;
        if (!m_RateByPlayer.Find(pid, rl) || !rl)
        {
            rl = new LFPG_RateLimiter();
            m_RateByPlayer[pid] = rl;
        }

        return rl.Allow(now, st.RpcCooldownSeconds);
    }

    // Periodic cleanup: remove rate limiters for disconnected/idle players.
    // Runs every 5 minutes via CallLater. Prevents unbounded map growth.
    protected void PurgeStaleRateLimiters()
    {
        #ifdef SERVER
        float now = GetGame().GetTime() * 0.001;
        ref array<string> staleKeys = new array<string>;

        int i;
        for (i = 0; i < m_RateByPlayer.Count(); i = i + 1)
        {
            LFPG_RateLimiter rl = m_RateByPlayer.GetElement(i);
            if (!rl) continue;

            // If NextAllowed is far in the past, player is idle/disconnected
            float idleSec = now - rl.GetNextAllowed();
            if (idleSec > RATE_LIMITER_STALE_SEC)
            {
                staleKeys.Insert(m_RateByPlayer.GetKey(i));
            }
        }

        int removed = staleKeys.Count();
        int k;
        for (k = 0; k < removed; k = k + 1)
        {
            m_RateByPlayer.Remove(staleKeys[k]);
        }

        if (removed > 0)
        {
            LFPG_Util.Info("[RateLimiter] Purged " + removed.ToString() + " stale entries");
        }
        #endif
    }

    // ===========================
    // Vanilla wire storage
    // ===========================
    bool AddVanillaWire(string ownerDeviceId, LFPG_WireData wd)
    {
        if (ownerDeviceId == "" || !wd)
            return false;

        if (wd.m_SourcePort == "")
            wd.m_SourcePort = "output_1";

        ref array<ref LFPG_WireData> wires;
        if (!m_VanillaWires.Find(ownerDeviceId, wires) || !wires)
        {
            wires = new array<ref LFPG_WireData>;
            m_VanillaWires[ownerDeviceId] = wires;
        }

        LFPG_ServerSettings st = LFPG_Settings.Get();
        int maxWires = LFPG_MAX_WIRES_PER_DEVICE;
        if (st && st.MaxWiresPerDevice > 0)
        {
            maxWires = st.MaxWiresPerDevice;
        }

        if (wires.Count() >= maxWires)
            return false;

        // Deduplicate
        int i;
        for (i = 0; i < wires.Count(); i = i + 1)
        {
            LFPG_WireData e = wires[i];
            if (!e) continue;
            if (e.m_TargetDeviceId == wd.m_TargetDeviceId && e.m_TargetPort == wd.m_TargetPort && e.m_SourcePort == wd.m_SourcePort)
                return false;
        }

        wires.Insert(wd);

        // Incremental updates
        ReverseIdxAdd(wd.m_TargetDeviceId, wd.m_TargetPort, ownerDeviceId);
        PlayerWireCountAdd(wd.m_CreatorId, 1);
        MarkVanillaDirty();

        return true;
    }

    array<ref LFPG_WireData> GetVanillaWires(string ownerDeviceId)
    {
        ref array<ref LFPG_WireData> wires;
        if (m_VanillaWires.Find(ownerDeviceId, wires))
            return wires;
        return null;
    }

    // Get wires for ANY source device (LFPG or vanilla)
    array<ref LFPG_WireData> GetWiresForDevice(string deviceId)
    {
        // Try LFPG device first (generic: works for Generator, Splitter, etc.)
        EntityAI obj = LFPG_DeviceRegistry.Get().FindById(deviceId);
        if (obj)
        {
            if (LFPG_DeviceAPI.HasWireStore(obj))
            {
                return LFPG_DeviceAPI.GetDeviceWires(obj);
            }
        }

        // Try vanilla store
        return GetVanillaWires(deviceId);
    }

    // ===========================
    // Reverse index: "targetId|port" -> wire count + owner list
    // O(1) lookup instead of full scan.
    // ===========================
    void RebuildReverseIdx()
    {
        #ifdef SERVER
        m_ReverseIdx.Clear();
        m_ReverseOwners.Clear();

        // Scan LFPG wire-owning devices (Generator, Splitter, etc.)
        array<EntityAI> all = new array<EntityAI>;
        LFPG_DeviceRegistry.Get().GetAll(all);

        int i;
        for (i = 0; i < all.Count(); i = i + 1)
        {
            if (!LFPG_DeviceAPI.HasWireStore(all[i])) continue;

            string ownerId = LFPG_DeviceAPI.GetDeviceId(all[i]);
            ref array<ref LFPG_WireData> gWires = LFPG_DeviceAPI.GetDeviceWires(all[i]);
            if (!gWires) continue;

            int gw;
            for (gw = 0; gw < gWires.Count(); gw = gw + 1)
            {
                LFPG_WireData wd = gWires[gw];
                if (!wd) continue;

                string tPort = wd.m_TargetPort;
                if (tPort == "")
                {
                    tPort = "input_main";
                }

                string rKey = wd.m_TargetDeviceId + "|" + tPort;
                int prev = 0;
                m_ReverseIdx.Find(rKey, prev);
                m_ReverseIdx[rKey] = prev + 1;

                // Track owner reference
                ReverseOwnersInsert(rKey, ownerId);
            }
        }

        // Scan vanilla stores
        int vk;
        for (vk = 0; vk < m_VanillaWires.Count(); vk = vk + 1)
        {
            string vOwnerId = m_VanillaWires.GetKey(vk);
            ref array<ref LFPG_WireData> vWires = m_VanillaWires.GetElement(vk);
            if (!vWires) continue;

            int vw;
            for (vw = 0; vw < vWires.Count(); vw = vw + 1)
            {
                LFPG_WireData vwd = vWires[vw];
                if (!vwd) continue;

                string vtPort = vwd.m_TargetPort;
                if (vtPort == "")
                {
                    vtPort = "input_main";
                }

                string vrKey = vwd.m_TargetDeviceId + "|" + vtPort;
                int vprev = 0;
                m_ReverseIdx.Find(vrKey, vprev);
                m_ReverseIdx[vrKey] = vprev + 1;

                // Track owner reference
                ReverseOwnersInsert(vrKey, vOwnerId);
            }
        }
        #endif
    }

    // Helper: insert ownerDeviceId into m_ReverseOwners[rKey] (deduplicated)
    protected void ReverseOwnersInsert(string rKey, string ownerDeviceId)
    {
        ref array<string> owners;
        if (!m_ReverseOwners.Find(rKey, owners) || !owners)
        {
            owners = new array<string>;
            m_ReverseOwners[rKey] = owners;
        }
        int oi;
        for (oi = 0; oi < owners.Count(); oi = oi + 1)
        {
            if (owners[oi] == ownerDeviceId)
                return;
        }
        owners.Insert(ownerDeviceId);
    }

    // O(1) lookup via reverse index
    int CountWiresTargeting(string targetDeviceId, string targetPort)
    {
        #ifdef SERVER
        if (targetPort == "")
        {
            targetPort = "input_main";
        }

        string rKey = targetDeviceId + "|" + targetPort;
        int count = 0;
        m_ReverseIdx.Find(rKey, count);
        return count;
        #else
        return 0;
        #endif
    }

    // Incremental reverse index: add one wire entry + track owner
    void ReverseIdxAdd(string targetDeviceId, string targetPort, string ownerDeviceId = "")
    {
        #ifdef SERVER
        if (targetPort == "")
        {
            targetPort = "input_main";
        }
        string rKey = targetDeviceId + "|" + targetPort;
        int prev = 0;
        m_ReverseIdx.Find(rKey, prev);
        m_ReverseIdx[rKey] = prev + 1;

        // Track owner reference for directed removal
        if (ownerDeviceId != "")
        {
            ref array<string> owners;
            if (!m_ReverseOwners.Find(rKey, owners) || !owners)
            {
                owners = new array<string>;
                m_ReverseOwners[rKey] = owners;
            }
            // Deduplicate (same owner can have multiple wires to same target)
            bool found = false;
            int oi;
            for (oi = 0; oi < owners.Count(); oi = oi + 1)
            {
                if (owners[oi] == ownerDeviceId)
                {
                    found = true;
                    break;
                }
            }
            if (!found)
            {
                owners.Insert(ownerDeviceId);
            }
        }
        #endif
    }

    // Incremental reverse index: remove one wire entry
    void ReverseIdxRemove(string targetDeviceId, string targetPort, string ownerDeviceId = "")
    {
        #ifdef SERVER
        if (targetPort == "")
        {
            targetPort = "input_main";
        }
        string rKey = targetDeviceId + "|" + targetPort;
        int prev = 0;
        if (m_ReverseIdx.Find(rKey, prev))
        {
            if (prev <= 1)
            {
                m_ReverseIdx.Remove(rKey);
                m_ReverseOwners.Remove(rKey);
            }
            else
            {
                m_ReverseIdx[rKey] = prev - 1;
                // Note: owner ref stays until count reaches 0 or full rebuild.
                // This is safe because RemoveWiresTargeting validates ownership.
            }
        }
        #endif
    }

    // ===========================
    // Per-player wire counter (incremental O(1))
    // ===========================
    void PlayerWireCountAdd(string creatorId, int delta)
    {
        #ifdef SERVER
        if (creatorId == "") return;
        int prev = 0;
        m_WiresByPlayer.Find(creatorId, prev);
        int next = prev + delta;
        if (next < 0)
        {
            next = 0;
        }
        m_WiresByPlayer[creatorId] = next;
        #endif
    }

    // Full recount from all wire stores (used on self-heal)
    protected void RecountAllPlayerWires()
    {
        #ifdef SERVER
        m_WiresByPlayer.Clear();

        // Count LFPG device wires
        array<EntityAI> all = new array<EntityAI>;
        LFPG_DeviceRegistry.Get().GetAll(all);

        int i;
        for (i = 0; i < all.Count(); i = i + 1)
        {
            if (!LFPG_DeviceAPI.HasWireStore(all[i])) continue;

            ref array<ref LFPG_WireData> wires = LFPG_DeviceAPI.GetDeviceWires(all[i]);
            if (!wires) continue;

            int w;
            for (w = 0; w < wires.Count(); w = w + 1)
            {
                LFPG_WireData wd = wires[w];
                if (!wd || wd.m_CreatorId == "") continue;
                PlayerWireCountAdd(wd.m_CreatorId, 1);
            }
        }

        // Count vanilla wires
        int vk;
        for (vk = 0; vk < m_VanillaWires.Count(); vk = vk + 1)
        {
            ref array<ref LFPG_WireData> vWires = m_VanillaWires.GetElement(vk);
            if (!vWires) continue;

            int vw;
            for (vw = 0; vw < vWires.Count(); vw = vw + 1)
            {
                LFPG_WireData vwd = vWires[vw];
                if (!vwd || vwd.m_CreatorId == "") continue;
                PlayerWireCountAdd(vwd.m_CreatorId, 1);
            }
        }
        #endif
    }

    // Remove all wires targeting a specific device+port from known sources.
    // Uses m_ReverseOwners for directed lookup: only scans owners that
    // actually have wires to this target. O(affected_owners) instead of O(all_devices).
    int RemoveWiresTargeting(string targetDeviceId, string targetPort)
    {
        #ifdef SERVER
        int removed = 0;

        string normPort = targetPort;
        if (normPort == "")
        {
            normPort = "input_main";
        }
        string rKey = targetDeviceId + "|" + normPort;

        // Get list of owners that have wires to this target
        ref array<string> owners;
        if (!m_ReverseOwners.Find(rKey, owners) || !owners || owners.Count() == 0)
        {
            // No owners known — nothing to remove
            return 0;
        }

        // Copy owner list (we'll modify m_ReverseOwners during iteration)
        ref array<string> ownersCopy = new array<string>;
        int oc;
        for (oc = 0; oc < owners.Count(); oc = oc + 1)
        {
            ownersCopy.Insert(owners[oc]);
        }

        // Process each known owner
        int oi;
        for (oi = 0; oi < ownersCopy.Count(); oi = oi + 1)
        {
            string ownerId = ownersCopy[oi];

            // Try LFPG device
            EntityAI ownerObj = LFPG_DeviceRegistry.Get().FindById(ownerId);
            if (ownerObj && LFPG_DeviceAPI.HasWireStore(ownerObj))
            {
                ref array<ref LFPG_WireData> gWires = LFPG_DeviceAPI.GetDeviceWires(ownerObj);
                if (gWires)
                {
                    bool ownerChanged = false;
                    int gw = gWires.Count() - 1;
                    while (gw >= 0)
                    {
                        LFPG_WireData wd = gWires[gw];
                        if (wd && wd.m_TargetDeviceId == targetDeviceId && wd.m_TargetPort == targetPort)
                        {
                            PlayerWireCountAdd(wd.m_CreatorId, -1);
                            gWires.Remove(gw);
                            removed = removed + 1;
                            ownerChanged = true;
                            LFPG_Util.Info("[PortReplace] Removed wire from " + ownerId + " -> " + targetDeviceId + ":" + normPort);
                        }
                        gw = gw - 1;
                    }
                    if (ownerChanged)
                    {
                        ownerObj.SetSynchDirty();
                        QueueBroadcastOwner(ownerObj);
                        RequestPropagate(ownerId);
                    }
                }
                continue;
            }

            // Try vanilla store
            ref array<ref LFPG_WireData> vWires;
            if (m_VanillaWires.Find(ownerId, vWires) && vWires)
            {
                bool vChanged = false;
                int vw = vWires.Count() - 1;
                while (vw >= 0)
                {
                    LFPG_WireData vwd = vWires[vw];
                    if (vwd && vwd.m_TargetDeviceId == targetDeviceId && vwd.m_TargetPort == targetPort)
                    {
                        PlayerWireCountAdd(vwd.m_CreatorId, -1);
                        vWires.Remove(vw);
                        removed = removed + 1;
                        vChanged = true;
                        LFPG_Util.Info("[PortReplace] Removed vanilla wire from " + ownerId + " -> " + targetDeviceId + ":" + normPort);
                    }
                    vw = vw - 1;
                }
                if (vChanged)
                {
                    EntityAI vObj = LFPG_DeviceRegistry.Get().FindById(ownerId);
                    if (vObj)
                    {
                        QueueBroadcastVanilla(ownerId, vObj);
                    }
                    RequestPropagate(ownerId);
                }
            }
        }

        // Clean up reverse index for this target
        if (removed > 0)
        {
            m_ReverseIdx.Remove(rKey);
            m_ReverseOwners.Remove(rKey);
            MarkVanillaDirty();
            FlushBroadcasts();
        }

        return removed;
        #else
        return 0;
        #endif
    }

    // ===========================
    // Quotas / anti-grief (O(1) via incremental counter)
    // ===========================
    bool CanPlayerCreateAnotherWire(PlayerIdentity ident, out string reason)
    {
        reason = "";
        #ifdef SERVER
        if (!ident)
        {
            reason = "no identity";
            return false;
        }

        LFPG_ServerSettings st = LFPG_Settings.Get();
        int limit = LFPG_MAX_WIRES_PER_PLAYER;
        if (st && st.MaxWiresPerPlayer > 0)
        {
            limit = st.MaxWiresPerPlayer;
        }

        if (limit <= 0)
            return true;

        string pid = ident.GetPlainId();
        int count = 0;
        m_WiresByPlayer.Find(pid, count);

        if (count >= limit)
        {
            reason = "MaxWiresPerPlayer reached (" + count.ToString() + "/" + limit.ToString() + ")";
            return false;
        }
        #endif

        return true;
    }

    // ===========================
    // Wire geometry validation
    // ===========================
    bool ValidateWire(vector startPos, vector endPos, array<vector> waypoints, out string reason)
    {
        reason = "";

        int wpCount = 0;
        if (waypoints)
        {
            wpCount = waypoints.Count();
        }

        if (wpCount > LFPG_MAX_WAYPOINTS)
        {
            reason = "Too many waypoints";
            return false;
        }

        vector prev = startPos;
        float total = 0.0;

        int i;
        for (i = 0; i < wpCount; i = i + 1)
        {
            float seg = vector.Distance(prev, waypoints[i]);
            if (seg > LFPG_MAX_SEGMENT_LEN_M)
            {
                reason = "Segment too long";
                return false;
            }
            total = total + seg;
            prev = waypoints[i];
        }

        float lastSeg = vector.Distance(prev, endPos);
        if (lastSeg > LFPG_MAX_SEGMENT_LEN_M)
        {
            reason = "Last segment too long";
            return false;
        }
        total = total + lastSeg;

        if (total > LFPG_MAX_WIRE_LEN_M)
        {
            reason = "Wire too long total";
            return false;
        }

        return true;
    }

    // ===========================
    // Broadcast batching
    // ===========================
    // Queue a broadcast instead of sending immediately.
    // Call FlushBroadcasts() when all mutations are done.
    void QueueBroadcastOwner(EntityAI owner)
    {
        if (!owner) return;
        string devId = LFPG_DeviceAPI.GetDeviceId(owner);
        if (devId == "") return;
        m_PendingBroadcastLFPG[devId] = owner;
    }

    void QueueBroadcastVanilla(string ownerDeviceId, EntityAI ownerObj)
    {
        if (ownerDeviceId == "" || !ownerObj) return;
        m_PendingBroadcastVanilla[ownerDeviceId] = ownerObj;
    }

    // Flush all queued broadcasts (deduplicated by owner).
    // Called once after a batch of mutations finishes.
    void FlushBroadcasts()
    {
        // Flush LFPG owners
        int i;
        for (i = 0; i < m_PendingBroadcastLFPG.Count(); i = i + 1)
        {
            EntityAI owner = m_PendingBroadcastLFPG.GetElement(i);
            if (owner)
            {
                BroadcastOwnerWires(owner);
            }
        }
        m_PendingBroadcastLFPG.Clear();

        // Flush vanilla owners
        int v;
        for (v = 0; v < m_PendingBroadcastVanilla.Count(); v = v + 1)
        {
            string vId = m_PendingBroadcastVanilla.GetKey(v);
            EntityAI vObj = m_PendingBroadcastVanilla.GetElement(v);
            if (vObj)
            {
                BroadcastVanillaWires(vId, vObj);
            }
        }
        m_PendingBroadcastVanilla.Clear();
    }

    // ===========================
    // Sync: LFPG source -> clients
    // ===========================
    void BroadcastOwnerWires(EntityAI owner)
    {
        if (!owner) return;

        string json = LFPG_DeviceAPI.GetWiresJSON(owner);
        string ownerId = LFPG_DeviceAPI.GetDeviceId(owner);

        array<Man> players = new array<Man>;
        GetGame().GetPlayers(players);

        int low = 0;
        int high = 0;
        owner.GetNetworkID(low, high);

        LFPG_Util.Info("[BroadcastOwnerWires] owner=" + ownerId + " net=" + low.ToString() + ":" + high.ToString() + " type=" + owner.GetType() + " jsonLen=" + json.Length().ToString());

        // v0.7.11 (A3): Precompute squared threshold for player distance culling.
        float syncMaxDist = LFPG_CULL_DISTANCE_M + 20.0;
        float syncMaxDistSq = syncMaxDist * syncMaxDist;
        vector ownerPos = owner.GetPosition();

        int i;
        for (i = 0; i < players.Count(); i = i + 1)
        {
            PlayerBase pb = PlayerBase.Cast(players[i]);
            if (!pb) continue;

            // v0.7.11 (A3): Compare in squared domain — eliminates sqrt per player.
            if (LFPG_WorldUtil.DistSq(pb.GetPosition(), ownerPos) > syncMaxDistSq)
                continue;

            ScriptRPC rpc = new ScriptRPC();
            rpc.Write((int)LFPG_RPC_SubId.SYNC_OWNER_WIRES);
            rpc.Write(ownerId);
            rpc.Write(low);
            rpc.Write(high);
            rpc.Write(json);
            rpc.Send(pb, LFPG_RPC_CHANNEL, true, null);
        }
    }

    // ===========================
    // Sync: vanilla source -> clients
    // ===========================
    void BroadcastVanillaWires(string ownerDeviceId, EntityAI ownerObj)
    {
        if (ownerDeviceId == "" || !ownerObj) return;

        ref array<ref LFPG_WireData> wires = GetVanillaWires(ownerDeviceId);

        // Serialize using PersistBlob format (same as LFPG)
        LFPG_PersistBlob blob = new LFPG_PersistBlob();
        blob.ver = LFPG_PERSIST_VER;
        if (wires)
        {
            int w;
            for (w = 0; w < wires.Count(); w = w + 1)
            {
                blob.wires.Insert(wires[w]);
            }
        }

        string json;
        string err;
        if (!JsonFileLoader<LFPG_PersistBlob>.MakeData(blob, json, err, false))
        {
            json = "";
        }

        array<Man> players = new array<Man>;
        GetGame().GetPlayers(players);

        int low = 0;
        int high = 0;
        ownerObj.GetNetworkID(low, high);

        // v0.7.11 (A3): Precompute squared threshold for player distance culling.
        float vSyncMaxDist = LFPG_CULL_DISTANCE_M + 20.0;
        float vSyncMaxDistSq = vSyncMaxDist * vSyncMaxDist;
        vector ownerObjPos = ownerObj.GetPosition();

        int i;
        for (i = 0; i < players.Count(); i = i + 1)
        {
            PlayerBase pb = PlayerBase.Cast(players[i]);
            if (!pb) continue;

            // v0.7.11 (A3): Compare in squared domain — eliminates sqrt per player.
            if (LFPG_WorldUtil.DistSq(pb.GetPosition(), ownerObjPos) > vSyncMaxDistSq)
                continue;

            ScriptRPC rpc = new ScriptRPC();
            rpc.Write((int)LFPG_RPC_SubId.SYNC_OWNER_WIRES);
            rpc.Write(ownerDeviceId);
            rpc.Write(low);
            rpc.Write(high);
            rpc.Write(json);
            rpc.Send(pb, LFPG_RPC_CHANNEL, true, null);
        }
    }

    // ===========================
    // Sync: vanilla source -> single player (unicast)
    // ===========================
    void SendVanillaWiresTo(PlayerBase player, string ownerDeviceId, EntityAI ownerObj)
    {
        if (!player || ownerDeviceId == "" || !ownerObj) return;

        ref array<ref LFPG_WireData> wires = GetVanillaWires(ownerDeviceId);

        LFPG_PersistBlob blob = new LFPG_PersistBlob();
        blob.ver = LFPG_PERSIST_VER;
        if (wires)
        {
            int w;
            for (w = 0; w < wires.Count(); w = w + 1)
            {
                blob.wires.Insert(wires[w]);
            }
        }

        string json;
        string err;
        if (!JsonFileLoader<LFPG_PersistBlob>.MakeData(blob, json, err, false))
        {
            json = "";
        }

        int low = 0;
        int high = 0;
        ownerObj.GetNetworkID(low, high);

        ScriptRPC rpc = new ScriptRPC();
        rpc.Write((int)LFPG_RPC_SubId.SYNC_OWNER_WIRES);
        rpc.Write(ownerDeviceId);
        rpc.Write(low);
        rpc.Write(high);
        rpc.Write(json);
        rpc.Send(player, LFPG_RPC_CHANNEL, true, null);
    }

    // ===========================
    // Full sync to joining player
    // ===========================
    void SendFullSyncTo(PlayerBase player)
    {
        if (!player) return;

        vector pp = player.GetPosition();
        float maxDist = LFPG_CULL_DISTANCE_M + 20.0;
        // v0.7.11 (A3): Precompute squared threshold for distance culling.
        float maxDistSq = maxDist * maxDist;

        array<EntityAI> all = new array<EntityAI>;
        LFPG_DeviceRegistry.Get().GetAll(all);

        LFPG_Util.Info("[FullSync] devices=" + all.Count().ToString() + " playerPos=" + pp.ToString());

        // Sync LFPG wire-owning devices (Generator, Splitter, etc.)
        int i;
        for (i = 0; i < all.Count(); i = i + 1)
        {
            if (!LFPG_DeviceAPI.HasWireStore(all[i])) continue;

            // v0.7.11 (A3): Compare in squared domain — eliminates sqrt per device.
            if (LFPG_WorldUtil.DistSq(pp, all[i].GetPosition()) > maxDistSq)
                continue;

            string devId = LFPG_DeviceAPI.GetDeviceId(all[i]);
            string json = LFPG_DeviceAPI.GetWiresJSON(all[i]);

            ScriptRPC rpc = new ScriptRPC();
            rpc.Write((int)LFPG_RPC_SubId.SYNC_OWNER_WIRES);
            rpc.Write(devId);

            int low = 0;
            int high = 0;
            all[i].GetNetworkID(low, high);
            rpc.Write(low);
            rpc.Write(high);

            LFPG_Util.Info("[FullSync] LFPG dev=" + devId + " net=" + low.ToString() + ":" + high.ToString() + " type=" + all[i].GetType() + " jsonLen=" + json.Length().ToString());

            rpc.Write(json);

            rpc.Send(player, LFPG_RPC_CHANNEL, true, null);
        }

        // Sync vanilla source wires (UNICAST to this player only)
        int vk;
        for (vk = 0; vk < m_VanillaWires.Count(); vk = vk + 1)
        {
            string vId = m_VanillaWires.GetKey(vk);
            EntityAI vObj = LFPG_DeviceRegistry.Get().FindById(vId);
            if (!vObj) continue;

            // v0.7.11 (A3): Compare in squared domain — eliminates sqrt per vanilla device.
            if (LFPG_WorldUtil.DistSq(pp, vObj.GetPosition()) > maxDistSq)
                continue;

            SendVanillaWiresTo(player, vId, vObj);
        }
    }

    // ===========================
    // ===========================
    // Load allocation (v0.7.8)
    // ===========================

    // Recursive load allocation: processes output wires in order (index 0 first).
    // Earlier wires have priority. Last wires that exceed capacity are overloaded.
    // Returns actual load consumed (after cuts) so upstream can reclaim unused capacity.
    // allocVisited: cycle guard (device IDs already processed).
    float AllocateDeviceLoad(string deviceId, float availableCapacity, map<string, bool> allocVisited)
    {
        array<ref LFPG_WireData> wires = GetWiresForDevice(deviceId);
        if (!wires || wires.Count() == 0)
            return 0.0;

        float totalUsed = 0.0;
        int overloadMask = 0;

        int i;
        for (i = 0; i < wires.Count(); i = i + 1)
        {
            LFPG_WireData wd = wires[i];
            if (!wd || wd.m_TargetDeviceId == "")
                continue;

            string tid = wd.m_TargetDeviceId;

            // Cycle guard
            bool alreadyVisited = false;
            if (allocVisited.Find(tid, alreadyVisited) && alreadyVisited)
                continue;

            EntityAI target = LFPG_DeviceRegistry.Get().FindById(tid);
            if (!target)
            {
                target = LFPG_DeviceAPI.ResolveVanillaDevice(tid);
            }
            if (!target)
                continue;

            float remaining = availableCapacity - totalUsed;
            float wireLoad = 0.0;

            bool targetOwnsWires = LFPG_DeviceAPI.HasWireStore(target);

            if (targetOwnsWires)
            {
                // Target is a passthrough device (splitter): recurse into it.
                // The splitter gets whatever capacity remains.
                allocVisited[tid] = true;

                if (remaining <= 0.001)
                {
                    // No capacity: overload this wire, turn off all downstream
                    if (i < 31)
                    {
                        overloadMask = overloadMask | (1 << i);
                    }
                    TurnOffDownstream(tid, allocVisited);
                    LFPG_DeviceAPI.SetPowered(target, false);
                    wireLoad = 0.0;
                }
                else
                {
                    // Splitter is powered, allocate its outputs recursively
                    LFPG_DeviceAPI.SetPowered(target, true);
                    wireLoad = AllocateDeviceLoad(tid, remaining, allocVisited);
                }
            }
            else
            {
                // Target is a leaf consumer
                wireLoad = LFPG_DeviceAPI.GetConsumption(target);

                if (wireLoad > remaining + 0.001)
                {
                    // Overloaded: turn off this consumer, mark wire
                    if (i < 31)
                    {
                        overloadMask = overloadMask | (1 << i);
                    }
                    LFPG_DeviceAPI.SetPowered(target, false);
                    LFPG_Util.Debug("[AllocLoad] OVERLOAD wire " + i.ToString() + " on " + deviceId + " -> " + tid + " need=" + wireLoad.ToString() + " avail=" + remaining.ToString());
                    wireLoad = 0.0;
                }
                else
                {
                    LFPG_DeviceAPI.SetPowered(target, true);
                    LFPG_Util.Debug("[AllocLoad] OK wire " + i.ToString() + " on " + deviceId + " -> " + tid + " load=" + wireLoad.ToString() + " avail=" + remaining.ToString());
                }
            }

            totalUsed = totalUsed + wireLoad;
        }

        // Store overload mask on this device
        EntityAI deviceObj = LFPG_DeviceRegistry.Get().FindById(deviceId);
        if (!deviceObj)
        {
            deviceObj = LFPG_DeviceAPI.ResolveVanillaDevice(deviceId);
        }
        if (deviceObj)
        {
            LFPG_DeviceAPI.SetOverloadMask(deviceObj, overloadMask);
        }

        LFPG_Util.Debug("[AllocLoad] " + deviceId + " used=" + totalUsed.ToString() + "/" + availableCapacity.ToString() + " mask=" + overloadMask.ToString());
        return totalUsed;
    }

    // Turn off ALL devices downstream of a device (when it has zero remaining capacity).
    // Sets full overload mask on all wire-owning devices in the subtree.
    void TurnOffDownstream(string deviceId, map<string, bool> visited)
    {
        array<ref LFPG_WireData> wires = GetWiresForDevice(deviceId);
        if (!wires || wires.Count() == 0)
            return;

        // Set full overload mask on this device
        EntityAI deviceObj = LFPG_DeviceRegistry.Get().FindById(deviceId);
        if (!deviceObj)
        {
            deviceObj = LFPG_DeviceAPI.ResolveVanillaDevice(deviceId);
        }
        if (deviceObj)
        {
            // All wires overloaded (guard: shift is undefined for count >= 32)
            int wireCount = wires.Count();
            int fullMask = 0;
            if (wireCount >= 31)
            {
                fullMask = 0x7FFFFFFF;
            }
            else
            {
                fullMask = (1 << wireCount) - 1;
            }
            LFPG_DeviceAPI.SetOverloadMask(deviceObj, fullMask);
        }

        int i;
        for (i = 0; i < wires.Count(); i = i + 1)
        {
            LFPG_WireData wd = wires[i];
            if (!wd || wd.m_TargetDeviceId == "")
                continue;

            string tid = wd.m_TargetDeviceId;

            bool alreadyVisited = false;
            if (visited.Find(tid, alreadyVisited) && alreadyVisited)
                continue;
            visited[tid] = true;

            EntityAI target = LFPG_DeviceRegistry.Get().FindById(tid);
            if (!target)
            {
                target = LFPG_DeviceAPI.ResolveVanillaDevice(tid);
            }
            if (!target)
                continue;

            LFPG_DeviceAPI.SetPowered(target, false);

            if (LFPG_DeviceAPI.HasWireStore(target))
            {
                TurnOffDownstream(tid, visited);
            }
        }
    }

    // Propagation (universal, deduplicated)
    // ===========================
    void RequestPropagate(string sourceDeviceId)
    {
        #ifdef SERVER
        if (sourceDeviceId == "") return;

        // Deduplicate: if already queued for this source, skip
        bool alreadyQueued = false;
        if (m_PropagateQueued.Find(sourceDeviceId, alreadyQueued) && alreadyQueued)
        {
            LFPG_Util.Debug("[Propagate] SKIP duplicate for " + sourceDeviceId);
            return;
        }

        m_PropagateQueued[sourceDeviceId] = true;
        GetGame().GetCallQueue(CALL_CATEGORY_SYSTEM).CallLater(PropagateFrom, 50, false, sourceDeviceId);
        #endif
    }

    void PropagateFrom(string sourceDeviceId)
    {
        #ifdef SERVER
        // Clear dedup flag so future requests for this source are allowed
        m_PropagateQueued.Remove(sourceDeviceId);
        EntityAI srcObj = LFPG_DeviceRegistry.Get().FindById(sourceDeviceId);
        if (!srcObj)
        {
            LFPG_Util.Warn("[Propagate] srcObj NULL for " + sourceDeviceId);
            return;
        }

        // Check source state
        bool sourceOn = false;

        // LFPG-native source
        if (LFPG_DeviceAPI.IsSource(srcObj))
        {
            sourceOn = LFPG_DeviceAPI.GetSourceOn(srcObj);
        }
        else
        {
            // Vanilla source: check ComponentEnergyManager
            ComponentEnergyManager em = srcObj.GetCompEM();
            if (em)
            {
                sourceOn = em.IsWorking();
            }
        }

        LFPG_Util.Debug("[Propagate] src=" + srcObj.GetType() + " id=" + sourceDeviceId + " on=" + sourceOn.ToString());

        // BFS over wires
        ref array<string> queue = new array<string>;
        ref map<string, bool> visited = new map<string, bool>;

        queue.Insert(sourceDeviceId);
        visited[sourceDeviceId] = true;

        ref array<string> reachable = new array<string>;

        int qi = 0;
        while (qi < queue.Count())
        {
            string currentId = queue[qi];
            qi = qi + 1;

            // Get wires from ANY source (LFPG or vanilla)
            array<ref LFPG_WireData> wires = GetWiresForDevice(currentId);
            if (!wires)
            {
                LFPG_Util.Debug("[Propagate] BFS node=" + currentId + " -> NO wires (null)");
                continue;
            }

            LFPG_Util.Debug("[Propagate] BFS node=" + currentId + " -> wireCount=" + wires.Count().ToString());

            int i;
            for (i = 0; i < wires.Count(); i = i + 1)
            {
                LFPG_WireData wd = wires[i];
                if (!wd) continue;

                string tid = wd.m_TargetDeviceId;
                if (tid == "") continue;

                bool wasVisited = false;
                if (!visited.Find(tid, wasVisited))
                {
                    visited[tid] = true;
                    queue.Insert(tid);
                    reachable.Insert(tid);
                    LFPG_Util.Debug("[Propagate] BFS discovered: " + tid + " via " + currentId + ":" + wd.m_SourcePort + " -> " + wd.m_TargetPort);
                }
            }
        }

        LFPG_Util.Debug("[Propagate] reachable=" + reachable.Count().ToString());

        // Turn off consumers no longer reachable
        // Uses 'visited' map for O(1) lookup instead of O(n) ContainsString
        ref array<string> oldReach;
        if (m_LastReachableBySource.Find(sourceDeviceId, oldReach) && oldReach)
        {
            int j;
            bool wasReachable;
            for (j = 0; j < oldReach.Count(); j = j + 1)
            {
                string oldId = oldReach[j];
                wasReachable = false;
                visited.Find(oldId, wasReachable);
                if (!wasReachable)
                {
                    EntityAI o = LFPG_DeviceRegistry.Get().FindById(oldId);
                    if (!o)
                    {
                        o = LFPG_DeviceAPI.ResolveVanillaDevice(oldId);
                    }
                    if (o)
                    {
                        LFPG_DeviceAPI.SetPowered(o, false);
                    }
                }
            }
        }

        // v0.7.8: Recursive load allocation with per-wire overload.
        // Priority: earlier wires served first. Last wires cut if overloaded.
        float totalUsed = 0.0;
        float loadRatio = 0.0;

        if (sourceOn)
        {
            float capacity = LFPG_DeviceAPI.GetCapacity(srcObj);
            ref map<string, bool> allocVisited = new map<string, bool>;
            allocVisited[sourceDeviceId] = true;

            totalUsed = AllocateDeviceLoad(sourceDeviceId, capacity, allocVisited);

            if (capacity > 0.001)
            {
                loadRatio = totalUsed / capacity;
            }
            LFPG_Util.Info("[Propagate] load: used=" + totalUsed.ToString() + " capacity=" + capacity.ToString() + " ratio=" + loadRatio.ToString());
        }
        else
        {
            // Source OFF: turn off ALL reachable, clear all masks
            int k;
            for (k = 0; k < reachable.Count(); k = k + 1)
            {
                EntityAI o2 = LFPG_DeviceRegistry.Get().FindById(reachable[k]);
                if (!o2)
                {
                    o2 = LFPG_DeviceAPI.ResolveVanillaDevice(reachable[k]);
                }
                if (o2)
                {
                    LFPG_DeviceAPI.SetPowered(o2, false);
                    LFPG_DeviceAPI.SetOverloadMask(o2, 0);
                }
            }
            // Clear source overload mask too
            LFPG_DeviceAPI.SetOverloadMask(srcObj, 0);
        }

        LFPG_DeviceAPI.SetLoadRatio(srcObj, loadRatio);

        m_LastReachableBySource[sourceDeviceId] = reachable;
        #endif
    }

    // ===========================
    // Self-healing
    // ===========================
    void RequestGlobalSelfHeal()
    {
        #ifdef SERVER
        if (m_SelfHealQueued) return;
        m_SelfHealQueued = true;
        GetGame().GetCallQueue(CALL_CATEGORY_SYSTEM).CallLater(DoGlobalSelfHeal, 500, false);
        #endif
    }

    protected void DoGlobalSelfHeal()
    {
        #ifdef SERVER
        m_SelfHealQueued = false;
        ValidateAllWiresAndPropagate();
        #endif
    }

    void ValidateAllWiresAndPropagate()
    {
        #ifdef SERVER
        int ownersPruned = 0;
        int sourcesQueued = 0;

        // Step 1: Resolve all vanilla wire endpoints FIRST.
        // After restart, vanilla devices aren't in DeviceRegistry.
        // Spatial scan re-registers them so they appear in validIds below.
        // We scan: (a) m_VanillaWires owners and targets, and
        //          (b) LFPG device wire targets that use "vp:" IDs.

        // 1a) Vanilla wire owners and their targets
        int vr;
        for (vr = 0; vr < m_VanillaWires.Count(); vr = vr + 1)
        {
            string vrOwnerId = m_VanillaWires.GetKey(vr);
            if (!LFPG_DeviceRegistry.Get().FindById(vrOwnerId))
            {
                LFPG_DeviceAPI.ResolveVanillaDevice(vrOwnerId);
            }
            ref array<ref LFPG_WireData> vrWires = m_VanillaWires.GetElement(vr);
            if (vrWires)
            {
                int vrw;
                for (vrw = 0; vrw < vrWires.Count(); vrw = vrw + 1)
                {
                    LFPG_WireData vrWd = vrWires[vrw];
                    if (vrWd && vrWd.m_TargetDeviceId != "")
                    {
                        if (!LFPG_DeviceRegistry.Get().FindById(vrWd.m_TargetDeviceId))
                        {
                            LFPG_DeviceAPI.ResolveVanillaDevice(vrWd.m_TargetDeviceId);
                        }
                    }
                }
            }
        }

        // 1b) LFPG device wire targets that are vanilla ("vp:" prefix)
        array<EntityAI> preAll = new array<EntityAI>;
        LFPG_DeviceRegistry.Get().GetAll(preAll);
        int pa;
        for (pa = 0; pa < preAll.Count(); pa = pa + 1)
        {
            ref array<ref LFPG_WireData> lfWires = LFPG_DeviceAPI.GetDeviceWires(preAll[pa]);
            if (!lfWires) continue;
            int lw;
            for (lw = 0; lw < lfWires.Count(); lw = lw + 1)
            {
                LFPG_WireData lwd = lfWires[lw];
                if (!lwd) continue;
                string tid = lwd.m_TargetDeviceId;
                if (tid.IndexOf("vp:") == 0)
                {
                    if (!LFPG_DeviceRegistry.Get().FindById(tid))
                    {
                        LFPG_DeviceAPI.ResolveVanillaDevice(tid);
                    }
                }
            }
        }

        // Step 2: Get all registered devices (now includes resolved vanilla)
        // v0.7.4: prune null entries first (engine invalidation, streaming out)
        LFPG_DeviceRegistry.Get().PruneNullEntries();
        array<EntityAI> all = new array<EntityAI>;
        LFPG_DeviceRegistry.Get().GetAll(all);

        int deviceCount = all.Count();
        LFPG_Util.Debug("SelfHeal: scanning devices=" + deviceCount.ToString());

        // Step 3: Build valid device IDs ONCE for all PruneMissingTargets calls
        m_CachedValidIds = new map<string, bool>;
        int vi;
        for (vi = 0; vi < all.Count(); vi = vi + 1)
        {
            string did = LFPG_DeviceAPI.GetOrCreateDeviceId(all[vi]);
            if (did != "")
            {
                m_CachedValidIds[did] = true;
            }
        }

        // Step 4: Prune and propagate LFPG devices
        int i;
        for (i = 0; i < all.Count(); i = i + 1)
        {
            if (!LFPG_DeviceAPI.HasWireStore(all[i])) continue;

            bool changed = LFPG_DeviceAPI.PruneDeviceMissingTargets(all[i]);
            if (changed)
            {
                ownersPruned = ownersPruned + 1;
                BroadcastOwnerWires(all[i]);
            }

            string devId = LFPG_DeviceAPI.GetDeviceId(all[i]);
            if (LFPG_DeviceAPI.IsSource(all[i]) && LFPG_DeviceAPI.GetSourceOn(all[i]))
            {
                RequestPropagate(devId);
                sourcesQueued = sourcesQueued + 1;
            }
        }

        // Clear cache after all prune calls are done
        m_CachedValidIds = null;

        // Step 5: Propagate from vanilla sources
        int vk;
        for (vk = 0; vk < m_VanillaWires.Count(); vk = vk + 1)
        {
            string vId = m_VanillaWires.GetKey(vk);
            EntityAI vObj = LFPG_DeviceRegistry.Get().FindById(vId);
            if (!vObj) continue;

            if (LFPG_DeviceAPI.IsEnergySource(vObj))
            {
                RequestPropagate(vId);
                sourcesQueued = sourcesQueued + 1;
            }
        }

        LFPG_Util.Debug("SelfHeal: done. pruned=" + ownersPruned.ToString() + " propagated=" + sourcesQueued.ToString());

        // Full rebuild of indexes on self-heal (authoritative baseline)
        RebuildReverseIdx();
        RecountAllPlayerWires();

        // v0.7.3: purge m_LastReachableBySource entries for sources
        // that no longer exist. Prevents slow memory leak on servers
        // with frequent device destruction/construction cycles.
        PurgeStaleReachable();

        // v0.7.4: prune vanilla wires whose owner or target can't be resolved.
        // Devices that were moved/destroyed leave orphaned wires in the
        // central store. Persist the pruned state on next flush.
        PruneUnresolvableVanillaWires();
        #endif
    }

    // Remove m_LastReachableBySource entries whose sourceId
    // is no longer in the device registry or vanilla wire store.
    protected void PurgeStaleReachable()
    {
        #ifdef SERVER
        if (m_LastReachableBySource.Count() == 0)
            return;

        ref array<string> staleKeys = new array<string>;
        int i;
        for (i = 0; i < m_LastReachableBySource.Count(); i = i + 1)
        {
            string srcId = m_LastReachableBySource.GetKey(i);

            // Check if source still exists (LFPG or vanilla)
            EntityAI srcObj = LFPG_DeviceRegistry.Get().FindById(srcId);
            if (srcObj)
                continue;

            // Also check vanilla wire store (source might be vanilla-only)
            ref array<ref LFPG_WireData> vw;
            if (m_VanillaWires.Find(srcId, vw))
                continue;

            staleKeys.Insert(srcId);
        }

        int k;
        for (k = 0; k < staleKeys.Count(); k = k + 1)
        {
            m_LastReachableBySource.Remove(staleKeys[k]);
        }

        if (staleKeys.Count() > 0)
        {
            LFPG_Util.Debug("[SelfHeal] Purged " + staleKeys.Count().ToString() + " stale reachable entries");
        }
        #endif
    }

    // Returns cached valid IDs map if available (during self-heal cycle).
    // Devices call this from LFPG_PruneMissingTargets to avoid building
    // the same map N times. Returns null outside of self-heal.
    map<string, bool> GetCachedValidIds()
    {
        return m_CachedValidIds;
    }

    // v0.7.4: prune vanilla wire entries whose owner or target device
    // can no longer be resolved. After devices are moved or destroyed,
    // their position-based IDs change and wires become orphans.
    // Also removes empty owner entries from m_VanillaWires.
    protected void PruneUnresolvableVanillaWires()
    {
        #ifdef SERVER
        int totalPruned = 0;
        ref array<string> emptyOwners = new array<string>;

        int vk;
        for (vk = 0; vk < m_VanillaWires.Count(); vk = vk + 1)
        {
            string ownerId = m_VanillaWires.GetKey(vk);

            // Check if owner can be resolved
            EntityAI ownerObj = LFPG_DeviceRegistry.Get().FindById(ownerId);
            if (!ownerObj)
            {
                ownerObj = LFPG_DeviceAPI.ResolveVanillaDevice(ownerId);
            }
            if (!ownerObj)
            {
                // Owner gone: remove all wires for this owner
                ref array<ref LFPG_WireData> ownerWires = m_VanillaWires.GetElement(vk);
                int ownerCount = 0;
                if (ownerWires)
                {
                    ownerCount = ownerWires.Count();
                }
                totalPruned = totalPruned + ownerCount;
                emptyOwners.Insert(ownerId);
                continue;
            }

            // Owner exists: check each wire's target
            ref array<ref LFPG_WireData> wires = m_VanillaWires.GetElement(vk);
            if (!wires)
                continue;

            int w = wires.Count() - 1;
            while (w >= 0)
            {
                LFPG_WireData wd = wires[w];
                if (!wd || wd.m_TargetDeviceId == "")
                {
                    wires.Remove(w);
                    totalPruned = totalPruned + 1;
                    w = w - 1;
                    continue;
                }

                EntityAI tObj = LFPG_DeviceRegistry.Get().FindById(wd.m_TargetDeviceId);
                if (!tObj)
                {
                    tObj = LFPG_DeviceAPI.ResolveVanillaDevice(wd.m_TargetDeviceId);
                }
                if (!tObj)
                {
                    LFPG_Util.Debug("[VanillaPrune] Removed wire " + ownerId + " -> " + wd.m_TargetDeviceId + " (target unresolvable)");
                    wires.Remove(w);
                    totalPruned = totalPruned + 1;
                }

                w = w - 1;
            }

            // If owner has no remaining wires, mark for removal
            if (wires.Count() == 0)
            {
                emptyOwners.Insert(ownerId);
            }
        }

        // Remove empty owner entries
        int eo;
        for (eo = 0; eo < emptyOwners.Count(); eo = eo + 1)
        {
            m_VanillaWires.Remove(emptyOwners[eo]);
        }

        if (totalPruned > 0)
        {
            LFPG_Util.Info("[SelfHeal] Pruned " + totalPruned.ToString() + " unresolvable vanilla wire(s), " + emptyOwners.Count().ToString() + " empty owner(s)");
            MarkVanillaDirty();
        }
        #endif
    }

    // ===========================
    // Vanilla wire persistence (v0.7.4: deferred)
    // ===========================

    // Mark vanilla wire store as needing a save.
    // Actual disk I/O deferred to the next periodic flush.
    void MarkVanillaDirty()
    {
        #ifdef SERVER
        m_VanillaDirty = true;
        #endif
    }

    // Periodic callback: flush to disk only if dirty.
    // Called every LFPG_VANILLA_FLUSH_S seconds (default 30s).
    protected void FlushVanillaIfDirty()
    {
        #ifdef SERVER
        if (!m_VanillaDirty)
            return;

        SaveVanillaWires();
        m_VanillaDirty = false;
        #endif
    }

    // Explicit flush for shutdown/mission finish.
    // Call from MissionServer cleanup to ensure no data loss.
    void FlushVanillaOnShutdown()
    {
        #ifdef SERVER
        if (m_VanillaDirty)
        {
            LFPG_Util.Info("[VanillaWires] Flushing on shutdown...");
            SaveVanillaWires();
            m_VanillaDirty = false;
        }
        #endif
    }

    protected void SaveVanillaWires()
    {
        #ifdef SERVER
        // v0.7.16 H6: Don't overwrite if file was from a newer schema version.
        // Saving would strip unknown fields and downgrade the version marker.
        if (m_VanillaReadOnly)
        {
            LFPG_Util.Warn("[VanillaWires] SAVE BLOCKED: loaded from schema v" + m_VanillaLoadedVer.ToString() + " > current v" + LFPG_VANILLA_PERSIST_VER.ToString() + ". Upgrade the mod to save changes.");
            return;
        }

        if (!FileExist(VANILLA_WIRES_DIR))
            MakeDirectory(VANILLA_WIRES_DIR);

        // Build a flat array of owner+wire pairs for serialization
        LFPG_VanillaWireStore store = new LFPG_VanillaWireStore();

        int vk;
        for (vk = 0; vk < m_VanillaWires.Count(); vk = vk + 1)
        {
            string ownerId = m_VanillaWires.GetKey(vk);
            ref array<ref LFPG_WireData> wires = m_VanillaWires.GetElement(vk);
            if (!wires) continue;

            int w;
            for (w = 0; w < wires.Count(); w = w + 1)
            {
                LFPG_WireData wd = wires[w];
                if (!wd) continue;

                LFPG_VanillaWireEntry entry = new LFPG_VanillaWireEntry();
                entry.ownerDeviceId = ownerId;
                entry.targetDeviceId = wd.m_TargetDeviceId;
                entry.targetPort = wd.m_TargetPort;
                entry.sourcePort = wd.m_SourcePort;
                entry.creatorId = wd.m_CreatorId;

                // Persist waypoints (v0.7.3)
                if (wd.m_Waypoints && wd.m_Waypoints.Count() > 0)
                {
                    int wp;
                    for (wp = 0; wp < wd.m_Waypoints.Count(); wp = wp + 1)
                    {
                        entry.waypoints.Insert(wd.m_Waypoints[wp]);
                    }
                }

                store.entries.Insert(entry);
            }
        }

        // v0.7.15 (Sprint 3 P2b): Atomic save with backup rotation
        if (LFPG_FileUtil.AtomicSaveVanillaWires(VANILLA_WIRES_FILE, store))
        {
            LFPG_Util.Info("[VanillaWires] Saved " + store.entries.Count().ToString() + " entries (atomic)");
        }
        else
        {
            LFPG_Util.Error("[VanillaWires] Atomic save failed!");
        }
        #endif
    }

    protected void LoadVanillaWires()
    {
        #ifdef SERVER
        // v0.7.15 (Sprint 3 P2b): Attempt backup restore if main file missing
        if (!LFPG_FileUtil.EnsureFileOrRestore(VANILLA_WIRES_FILE))
        {
            LFPG_Util.Info("[VanillaWires] No saved file found, starting fresh.");
            return;
        }

        LFPG_VanillaWireStore store = new LFPG_VanillaWireStore();
        string err;
        if (!JsonFileLoader<LFPG_VanillaWireStore>.LoadFile(VANILLA_WIRES_FILE, store, err))
        {
            LFPG_Util.Warn("[VanillaWires] Load failed: " + err);
            return;
        }

        if (!store.entries)
        {
            LFPG_Util.Info("[VanillaWires] Loaded empty store.");
            return;
        }

        // v0.7.16 H6: Track loaded version for save guard
        m_VanillaLoadedVer = store.ver;

        // v0.7.15 (Sprint 3 P1): Apply migration chain
        int oldVer = store.ver;
        int finalVer = LFPG_Migrators.MigrateVanillaStore(store);
        if (finalVer != oldVer)
        {
            LFPG_Util.Info("[VanillaWires] Migrated schema v" + oldVer.ToString() + " → v" + finalVer.ToString());
        }

        // v0.7.16 H6: If loaded from a newer schema, enter read-only mode
        if (m_VanillaLoadedVer > LFPG_VANILLA_PERSIST_VER)
        {
            m_VanillaReadOnly = true;
            LFPG_Util.Warn("[VanillaWires] Schema v" + m_VanillaLoadedVer.ToString() + " > current v" + LFPG_VANILLA_PERSIST_VER.ToString() + ". Entering READ-ONLY mode to protect data. Upgrade the mod.");
        }

        int loaded = 0;
        int discarded = 0;
        int duplicates = 0;

        // v0.7.16 H3: Map-based O(N) dedup per owner instead of O(N²) IsDuplicate
        ref map<string, ref map<string, bool>> dedupByOwner = new map<string, ref map<string, bool>>;

        int i;
        for (i = 0; i < store.entries.Count(); i = i + 1)
        {
            LFPG_VanillaWireEntry entry = store.entries[i];
            if (!entry) continue;
            if (entry.ownerDeviceId == "" || entry.targetDeviceId == "")
            {
                discarded = discarded + 1;
                continue;
            }

            LFPG_WireData wd = new LFPG_WireData();
            wd.m_TargetDeviceId = entry.targetDeviceId;
            wd.m_TargetPort = entry.targetPort;
            wd.m_SourcePort = entry.sourcePort;
            wd.m_CreatorId = entry.creatorId;

            // Restore waypoints (v0.7.3)
            if (entry.waypoints && entry.waypoints.Count() > 0)
            {
                int wp;
                for (wp = 0; wp < entry.waypoints.Count(); wp = wp + 1)
                {
                    wd.m_Waypoints.Insert(entry.waypoints[wp]);
                }
            }

            // v0.7.15 (Sprint 3 P2): Exhaustive per-wire validation
            if (!LFPG_WireHelper.ValidateWireData(wd, "VanillaWires"))
            {
                discarded = discarded + 1;
                continue;
            }

            // v0.7.16 H3: O(1) dedup via map per owner
            ref map<string, bool> ownerDedup;
            if (!dedupByOwner.Find(entry.ownerDeviceId, ownerDedup) || !ownerDedup)
            {
                ownerDedup = new map<string, bool>;
                dedupByOwner.Set(entry.ownerDeviceId, ownerDedup);
            }

            string dedupKey = wd.m_TargetDeviceId + "|" + wd.m_TargetPort + "|" + wd.m_SourcePort;
            bool isDup = false;
            ownerDedup.Find(dedupKey, isDup);
            if (isDup)
            {
                duplicates = duplicates + 1;
                continue;
            }
            ownerDedup.Set(dedupKey, true);

            // Insert into wire map
            ref array<ref LFPG_WireData> wires;
            if (!m_VanillaWires.Find(entry.ownerDeviceId, wires) || !wires)
            {
                wires = new array<ref LFPG_WireData>;
                m_VanillaWires[entry.ownerDeviceId] = wires;
            }

            wires.Insert(wd);
            loaded = loaded + 1;
        }

        string loadMsg = "[VanillaWires] Loaded " + loaded.ToString() + " entries from " + store.entries.Count().ToString();
        if (discarded > 0)
        {
            loadMsg = loadMsg + " (discarded " + discarded.ToString() + " corrupt)";
        }
        if (duplicates > 0)
        {
            loadMsg = loadMsg + " (removed " + duplicates.ToString() + " duplicates)";
        }
        LFPG_Util.Info(loadMsg);
        #endif
    }
};
