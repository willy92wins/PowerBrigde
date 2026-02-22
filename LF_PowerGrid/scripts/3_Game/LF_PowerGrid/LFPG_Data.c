// =========================================================
// LF_PowerGrid - serializable data
// =========================================================

class LFPG_WireData
{
    // Versioned fields (Phase 1)
    string m_TargetDeviceId;
    string m_TargetPort;

    // Optional/forward-compatible fields
    // Source OUT port on the owner (Phase1 default is "output_1").
    // If empty on old saves, treat as "output_1".
    // Note: uses literal here (not LFPG_PORT_OUTPUT_1) to avoid
    // initialization order dependency between Data and Defines.
    string m_SourcePort = "output_1";

    // Creator PlayerIdentity plainId (for quotas/permissions). May be empty on old saves.
    string m_CreatorId;

    ref array<vector> m_Waypoints;

    void LFPG_WireData()
    {
        m_Waypoints = new array<vector>;
    }
};

// Per-device wire persistence blob (serialized to JSON string in OnStoreSave).
// Schema version history:
//   v1 (original): ver, wires[]
//   v2 (Sprint 3): no field changes, establishes migration chain + sanitization
//   v3 (Sprint 4, planned): may add m_Priority, m_Flags per wire
class LFPG_PersistBlob
{
    int ver = LFPG_PERSIST_VER;
    ref array<ref LFPG_WireData> wires;

    void LFPG_PersistBlob()
    {
        wires = new array<ref LFPG_WireData>;
    }
};

// Vanilla wire persistence (central store, saved to profile JSON)
class LFPG_VanillaWireEntry
{
    string ownerDeviceId;
    string targetDeviceId;
    string targetPort;
    string sourcePort;
    string creatorId;
    ref array<vector> waypoints;

    void LFPG_VanillaWireEntry()
    {
        waypoints = new array<vector>;
    }
};

// Schema version history:
//   v1 (original): ver, entries[]
//   v2 (Sprint 3): no field changes, establishes migration chain + sanitization
class LFPG_VanillaWireStore
{
    int ver = LFPG_VANILLA_PERSIST_VER;
    ref array<ref LFPG_VanillaWireEntry> entries;

    void LFPG_VanillaWireStore()
    {
        entries = new array<ref LFPG_VanillaWireEntry>;
    }
};
