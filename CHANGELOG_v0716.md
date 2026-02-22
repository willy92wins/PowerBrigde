# LF_PowerGrid v0.7.16 — Hotfix: Audit Fixes

## Resumen

Hotfix que cierra 6 hallazgos de auditoría identificados en revisiones internas y externas del código v0.7.15. Blinda la persistencia antes del Sprint 4 (modelo eléctrico) y mejora el rendimiento de carga.

**Versión**: v0.7.15 → v0.7.16
**Archivos modificados**: 6 | **Líneas añadidas**: ~107

---

## H1: Log de migración muerto en DeserializeJSON

**Archivo**: `LFPG_WireHelper.c`

`MigrateBlob()` actualizaba `blob.ver` in-place antes de retornar. La comparación `finalVer != blob.ver` siempre era `false`, impidiendo el log de migración.

Fix: guardar `int oldVer = blob.ver` antes de llamar a `MigrateBlob()`. Patrón idéntico al que ya usaba `LoadVanillaWires` correctamente.

---

## H2: Waypoints fuera de rango — discard en vez de clamp

**Archivo**: `LFPG_WireHelper.c`

El clamp de waypoints al borde del mapa (v0.7.15) convertía datos corruptos (ej. X=999999) en cables "espagueti" que cruzaban todo el mapa, causando artefactos visuales y degradación de FPS.

Fix en dos niveles:
1. **Rango absoluto**: waypoint fuera de COORD_MIN/MAX → **descartar wire completo** (era clamp, ahora discard)
2. **Distancia inter-waypoint** (NUEVO): si dos waypoints consecutivos están a más de `LFPG_MAX_WIRE_LEN_M` (250m), descartar wire. Valida topología real sin necesidad de conocer posiciones de devices.

---

## H3: Deduplicación O(N²) → O(N) con map

**Archivos**: `LFPG_WireHelper.c`, `LFPG_NetworkManager.c`

`IsDuplicate()` iteraba linealmente el array de wires existentes por cada wire nuevo durante la deserialización. Para N wires, complejidad O(N²).

Fix: durante `DeserializeJSON` y `LoadVanillaWires`, se usa un `map<string, bool>` temporal con key compuesta `targetDeviceId|targetPort|sourcePort`. Lookup O(1) por wire → O(N) total.

`IsDuplicate()` (iteración lineal) se mantiene para uso en runtime (`AddWire` con pocos wires) donde el map no vale la pena.

---

## H4: Read-back atómico configurable

**Archivos**: `LFPG_FileUtil.c`, `LFPG_Settings.c`

El paso de read-back verification en el guardado atómico duplica el I/O. Para archivos grandes (>5MB), esto puede causar lag.

Fix: nuevo campo `AtomicVerifyReadback` (bool, default `true`) en `LFPG_ServerSettings`. Si es `false`, el read-back se salta y se confía en el `return true` de `SaveFile()`. Default seguro, control del admin.

---

## H6: Read-only mode para versiones futuras

**Archivo**: `LFPG_NetworkManager.c`

Si un archivo de vanilla wires fue guardado por una versión más nueva del mod (ej. v3 schema), sobrescribirlo con la versión actual (v2) perdería campos desconocidos.

Fix:
- Al cargar, si `store.ver > LFPG_VANILLA_PERSIST_VER`, activa `m_VanillaReadOnly = true`
- `SaveVanillaWires()` bloquea la escritura y emite warning prominente: "Upgrade the mod to save changes"
- Para LFPG devices (OnStoreSave): DayZ controla cuándo se llama, no podemos bloquear. El `MigrateBlob()` ya logea warning cuando `ver > actual`

---

## H7: String constants para port names

**Archivo**: `LFPG_Defines.c`, `LFPG_WireHelper.c`

Literales `"output_1"` y `"input_1"` repetidos 16+ veces en el codebase. Centralizar en constantes reduce presión en GC y previene typos.

Nuevas constantes:
- `LFPG_PORT_OUTPUT_1 = "output_1"`
- `LFPG_PORT_INPUT_1 = "input_1"`

Aplicadas en archivos modificados (WireHelper). Los 16 usos restantes en archivos no tocados se actualizarán en Sprint 4.

---

## Archivos del Hotfix

| Archivo | Capa | Cambio | Líneas (v0.7.15 → v0.7.16) |
|---------|------|--------|---------------------------|
| `LFPG_WireHelper.c` | 3_Game | H1 log fix, H2 discard+distance, H3 map dedup, H7 constants | 375 → 405 (+30) |
| `LFPG_FileUtil.c` | 3_Game | H4 conditional read-back | 183 → 204 (+21) |
| `LFPG_Settings.c` | 3_Game | H4 AtomicVerifyReadback field | 105 → 113 (+8) |
| `LFPG_Defines.c` | 3_Game | H7 port constants, updated COORD docs, version bump | 237 → 244 (+7) |
| `LFPG_Data.c` | 3_Game | Init order comment for m_SourcePort default | 71 → 73 (+2) |
| `LFPG_NetworkManager.c` | 4_World | H3 map dedup, H6 read-only mode | 1777 → 1816 (+39) |
| `config.cpp` | Raíz | Version bump 0.7.16 | (+1) |

---

## Enforce Script compliance

- ✅ 0 ternarios
- ✅ 0 ++/--
- ✅ Todas las variables con tipo explícito
- ✅ Null checks antes de uso
- ✅ NaN guards con `val != val`
- ✅ Brace balance verificado
- ✅ Cross-references verificadas (FileUtil, Migrators, port constants, AtomicVerifyReadback, ReadOnly mode)
- ✅ `#ifdef SERVER` donde corresponde
- ✅ H5 labels corregidos a H6/H7 en todos los comentarios

---

## Nota sobre H5 (frecuencia de guardado)

El dirty flag + timer de coalescencia para `SaveVanillaWires()` ya existía desde v0.7.4:
- `MarkVanillaDirty()` → flag
- `FlushVanillaIfDirty()` → timer cada 30s (`LFPG_VANILLA_FLUSH_S`)
- `FlushVanillaOnShutdown()` → flush explícito al apagar

No se necesitaron cambios. La auditoría externa lo señaló pero la implementación ya estaba en su lugar.

---

## Testing checklist

### H1: Log de migración
- [ ] Editar JSON de un device a `ver: 1` → al cargar, log muestra "Migrated schema v1 → v2"

### H2: Waypoints
- [ ] Wire con waypoint X=999999: wire descartado, log "out of range", no crash
- [ ] Wire con waypoints separados 300m (>250m MAX_WIRE_LEN_M): wire descartado, log "too far"
- [ ] Wire con waypoints normales (dentro de 250m): persiste correctamente
- [ ] Wire con waypoint NaN: sigue descartándose correctamente (regresión)

### H3: Deduplicación
- [ ] JSON con 200+ wires carga sin lag medible
- [ ] Wire duplicado exacto: dedup correcta, log "duplicate"
- [ ] Vanilla wires con duplicados por owner: dedup por owner correcto

### H4: AtomicVerifyReadback
- [ ] Default (true): guardado atómico con read-back, comportamiento idéntico a v0.7.15
- [ ] Setting a false: guardado sin read-back, funcional, más rápido

### H6: Read-only mode
- [ ] Editar vanilla_wires.json a `ver: 99` → carga OK, log "READ-ONLY mode"
- [ ] Conectar cable con vanilla device → dirty flag se activa
- [ ] Flush timer: "SAVE BLOCKED" en log, archivo no se modifica

### Regresión
- [ ] Cable simple → persiste tras restart
- [ ] Cable con waypoints → persiste
- [ ] Cortar cable → persiste
- [ ] Splitter/Generator: wires persisten
- [ ] Vanilla generator: wires persisten
- [ ] Migración v1→v2: funcional con log visible (H1)
- [ ] Guardado atómico: .json + .bak creados
- [ ] Crash recovery: restauración desde .bak
