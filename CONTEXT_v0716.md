# LF_PowerGrid — Contexto v0.7.16

## Estado actual

LF_PowerGrid v0.7.16 — Hotfix post-auditoría. Persistencia blindada, lista para Sprint 4 (modelo eléctrico).

## Qué se acaba de completar (v0.7.16)

**Hotfix: 6 fixes de auditoría** sobre el código v0.7.15 (Sprint 3 - Persistencia):

| ID | Fix | Resumen |
|----|-----|---------|
| H1 | Log migración | `DeserializeJSON` ahora guarda `oldVer` antes de `MigrateBlob()` |
| H2 | Waypoints | Fuera de rango → descartar wire (era clamp). Nuevo: distancia inter-waypoint > 250m → discard |
| H3 | Dedup O(N) | `map<string,bool>` en deserialización. `IsDuplicate()` lineal se mantiene para runtime |
| H4 | Read-back | `AtomicVerifyReadback` en Settings (default true). Admin puede desactivar |
| H6 | Read-only | Si `ver > actual` → `m_VanillaReadOnly = true`, saves bloqueados |
| H7 | Port constants | `LFPG_PORT_OUTPUT_1`, `LFPG_PORT_INPUT_1` en Defines. 16 usos restantes pendientes |

H5 (dirty flag + timer para saves) ya existía desde v0.7.4 — no necesitó cambios.

## Qué viene siguiente: Sprint 4.1 — Topología del Grafo

**Particionado en 3 sub-sprints** (4.1 → 4.2 → 4.3) para reducir riesgo.

Sprint 4.1 (v0.7.17-v0.7.18):
1. Documento de diseño del grafo eléctrico
2. `LFPG_ElecGraph.c` — grafo en memoria con adjacency list
3. Rebuild desde wires existentes, operaciones incrementales
4. Detección de ciclos (DFS), prune de edges inválidos
5. Map de lookup O(1) por deviceId para escalabilidad

## Arquitectura de persistencia (ya implementada)

```
LFPG devices (Generator, Splitter)
  ├── DayZ OnStoreSave/Load → binario + JSON string
  ├── DeserializeJSON → MigrateBlob → ValidateWireData → map-dedup
  └── Schema: LFPG_PersistBlob.ver = 2

Vanilla wires (vanilla generators)
  ├── JSON file: $profile:LF_PowerGrid\vanilla_wires.json
  ├── Atomic save: temp→verify(optional)→backup→copy
  ├── LoadVanillaWires → EnsureFileOrRestore → Migrate → Validate → map-dedup
  ├── Save guard: m_VanillaReadOnly if ver > current
  ├── Deferred I/O: dirty flag + 30s flush timer
  └── Schema: LFPG_VanillaWireStore.ver = 2

Settings
  ├── JSON file: $profile:LF_PowerGrid\LF_PowerGrid.json
  ├── Atomic save with optional read-back (AtomicVerifyReadback)
  └── Backup restore on load
```

## Archivos clave del codebase (post v0.7.16)

| Archivo | Líneas | Responsabilidad |
|---------|--------|-----------------|
| LFPG_CableRenderer.c | 2363 | Rendering 2D Canvas + oclusión |
| LFPG_NetworkManager.c | 1816 | Server: wires, sync, vanilla persistence |
| LFPG_Actions.c | ~870 | Player actions (connect/cut/waypoint) |
| LFPG_PlayerRPC.c | ~860 | RPC validation server-side |
| LFPG_WiringClient.c | ~750 | Client wiring state machine |
| LFPG_Splitter.c | 527 | Splitter device logic |
| LFPG_WireHelper.c | 405 | Wire validation + serialization |
| LFPG_ConnectionRules.c | ~190 | Validation rules for connections |
| LFPG_Defines.c | 244 | Constants, enums, version |
| LFPG_FileUtil.c | 204 | Atomic save helper |
| LFPG_Settings.c | 113 | Server settings load/save |
| LFPG_Migrators.c | 108 | Schema migration chain |

## Sprints completados

1. ✅ Sprint 1 — Hardening (v0.7.11)
2. ✅ Sprint 2 — Coherencia Cliente-Servidor (v0.7.12)
3. ✅ Sprint 2.5 — Gate QA / Telemetría (v0.7.13-v0.7.14)
4. ✅ Sprint 3 — Persistencia y Compatibilidad (v0.7.15)
5. ✅ Hotfix — Audit Fixes (v0.7.16)

## Decisiones de diseño vigentes

- **Grafo en memoria**: reconstruido desde wires, no persistido. Wires = fuente de verdad.
- **Migración encadenada**: v1→v2→v3... cada migrador transforma al siguiente. Versiones futuras: load tolerante + read-only.
- **Event-driven**: no polling. Dirty flags + coalescencia para propagación (Sprint 4.2).
- **Budget per-tick**: limitar nodos evaluados por tick para evitar hitches (Sprint 4.2).
- **Port constants**: centralizados en Defines. Migración gradual de literales restantes.

## Enforce Script rules

No ternarios, no ++/--, tipos explícitos, null checks, NaN guards (`val != val`), `#ifdef SERVER`, map O(1) para búsquedas en bulk, string constants para literales repetidos, read-only mode para versiones futuras.
