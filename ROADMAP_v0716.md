# LF_PowerGrid — Roadmap Actualizado v0.7.16

Basado en: Roadmap v0.7.15r2 + Hotfix v0.7.16 completado.

---

## Principios de Escalabilidad (sin cambios, transversales)

### Principio 1: Cliente escalado por presupuesto
Sin cambios respecto a v0.7.12. Todo lo implementado sigue vigente.
Pendiente: presets de calidad (Sprint 5), degradación progresiva.

### Principio 2: Server event-driven
Sin cambios respecto a v0.7.12. Todo lo implementado sigue vigente.
Pendiente: dirty flags, coalescencia, budget de propagación (Sprint 4.2).

---

## Sprint 1 — Remate Hardening ✅ COMPLETADO (v0.7.11)

Sin cambios. Ver roadmap v0.7.12 para detalle.

---

## Sprint 2 — Coherencia Cliente-Servidor ✅ COMPLETADO (v0.7.12)

Sin cambios. B1-B4 implementados. Ver roadmap v0.7.12 para detalle.

---

## Sprint 2.5 — Gate QA / Telemetría ✅ COMPLETADO (v0.7.13 + v0.7.14)

Sin cambios. G1, G5, fixes críticos completados. Ver roadmap v0.7.14 para detalle.

---

## Sprint 3 — Persistencia y Compatibilidad ✅ COMPLETADO (v0.7.15)

Sin cambios. P1-P3 completados. Ver roadmap v0.7.15 y changelog v0.7.15 para detalle.

---

## Hotfix v0.7.16 — Audit Fixes ✅ COMPLETADO

**Versión**: v0.7.15 → v0.7.16
**Archivos modificados**: 6 | **Líneas añadidas**: ~107

| ID | Fix | Archivos | Estado |
|----|-----|----------|--------|
| H1 | Log migración muerto en DeserializeJSON | WireHelper | ✅ |
| H2 | Waypoint clamp → discard + distancia inter-waypoint | WireHelper | ✅ |
| H3 | IsDuplicate O(N²) → map O(N) en deserialización | WireHelper, NetworkManager | ✅ |
| H4 | AtomicVerifyReadback configurable | FileUtil, Settings | ✅ |
| H5 | Dirty flag + timer coalescencia para saves | — (ya existía desde v0.7.4) | ✅ preexistente |
| H6 | Read-only mode si versión persistida > actual | NetworkManager | ✅ |
| H7 | String constants para port names | Defines, WireHelper | ✅ |

Enforce Script compliance verificada. Ver changelog v0.7.16 para detalle completo.

---

## Sprint 4 — Modelo Eléctrico Formal ⬜

**Objetivo**: Grafo eléctrico en memoria, propagación event-driven, modelo de carga formal.
**Requiere**: Hotfix v0.7.16 completado (✅).
**Versión target**: v0.7.17 – v0.7.22

**Reestructurado en 3 sub-sprints** para reducir riesgo y permitir releases incrementales.

---

### Sprint 4.1 — Topología del Grafo ⬜ SIGUIENTE

**Objetivo**: Grafo en memoria reconstruido desde wires. Solo lectura + validación topológica.
**Versión target**: v0.7.17 – v0.7.18
**Estimación**: 2-3 sesiones

#### C1: Documento de diseño del grafo eléctrico

**Archivo**: `LFPG_ElectricalDesign.md` (doc interno, no código)

Decisiones a formalizar:
- Estructura del grafo: nodos (devices) + aristas (wires) + direccionalidad
- Tipos de nodo: Source (generator), Consumer (lamp), Passthrough (splitter), futuros (switch, fuse)
- Modelo de carga: wattage por dispositivo, capacidad por generador, propagación
- Prioridad: por orden de conexión (wire index) o campo explícito m_Priority
- Overload: qué ocurre al superar capacidad (corte último conectado, parpadeo, fusible)
- Ciclos: detección y manejo (evitar loops infinitos en propagación)
- Multi-source: qué pasa si un consumer recibe de múltiples generadores

#### C2a: Grafo en memoria — lectura

**Archivos**: nuevo `LFPG_ElecGraph.c` (4_World — necesita acceso a DeviceRegistry)

Estructuras:
- `LFPG_ElecNode`: deviceId, tipo (SOURCE/CONSUMER/PASSTHROUGH), ref a IDevice
- `LFPG_ElecEdge`: sourceNodeId, targetNodeId, wireRef, priority, flags
- `LFPG_ElecGraph`: mapa de nodos + aristas adjacency list
- `map<string, ref array<ref LFPG_ElecEdge>>` para lookup O(1) por deviceId

Operaciones:
- `RebuildFromDevices()`: reconstruye grafo completo desde DeviceRegistry + wires (startup)
- `AddWire()` / `RemoveWire()`: actualización incremental (operación normal)
- `AddDevice()` / `RemoveDevice()`: spawn/despawn de entities
- `GetUpstreamSources(deviceId)`: traza hacia atrás hasta generadores
- `GetDownstreamConsumers(deviceId)`: traza hacia adelante desde generador

Validación topológica:
- Detección de ciclos: DFS con visited set al AddWire, rechazo si crearía ciclo
- Nodos huérfanos: devices sin edges → no participan en propagación
- Edges inválidos: wire referenciando deviceId que no existe en grafo → prune

#### C2a-Test:

- [ ] Grafo se reconstruye correctamente al iniciar servidor con saves existentes
- [ ] Wire connect/disconnect actualiza grafo incrementalmente
- [ ] Ciclo detectado y rechazado al conectar wire
- [ ] Device spawn → aparece como nodo en grafo
- [ ] Device despawn → nodo y edges eliminados del grafo
- [ ] Sin regresiones en persistencia
- [ ] Performance: rebuild con 200 devices y 500 wires < 50ms

#### Archivos estimados Sprint 4.1

| Archivo | Capa | Cambio | Est. líneas |
|---------|------|--------|-------------|
| `LFPG_ElecGraph.c` | 4_World | **NUEVO** — grafo + topología | ~250-350 |
| `LFPG_IDevice.c` | 4_World | GetDeviceType() enum (SOURCE/CONSUMER/PASSTHROUGH) | +15 |
| `LFPG_TestDevices.c` | 4_World | Override GetDeviceType() | +6 |
| `LFPG_Splitter.c` | 4_World | Override GetDeviceType() | +3 |
| `LFPG_NetworkManager.c` | 4_World | Graph init en startup, AddWire/RemoveWire hooks | +40 |
| `LFPG_Defines.c` | 3_Game | DeviceType enum, version string | +10 |
| `config.cpp` | Raíz | Version bump | +1 |

**Definition of Done Sprint 4.1**:
- [ ] Grafo reconstruible desde wires existentes sin pérdida
- [ ] Ciclos detectados y rechazados
- [ ] Operaciones incrementales funcionales
- [ ] Checklist C2a-Test superado
- [ ] Enforce Script compliance
- [ ] Sin regresiones Sprint 1-3 + Hotfix

---

### Sprint 4.2 — Propagación Event-Driven ⬜

**Objetivo**: Estado eléctrico (powered/unpowered) propagado por el grafo en respuesta a eventos.
**Requiere**: Sprint 4.1 completado.
**Versión target**: v0.7.19 – v0.7.20
**Estimación**: 3-4 sesiones

Incluye: PropagateFrom (BFS), dirty flags, coalescencia, budget per-tick, migración v2→v3 (m_Priority, m_Flags), SetPowered() en devices.

Ver roadmap v0.7.15r2 para detalle completo de C2b, C3a y C2b-Test.

---

### Sprint 4.3 — Modelo de Carga y Overload ⬜

**Objetivo**: Wattage, capacidad, prioridad por wire, visual de overload.
**Requiere**: Sprint 4.2 completado.
**Versión target**: v0.7.21 – v0.7.22
**Estimación**: 3-4 sesiones

Incluye: GetWattage(), GetCapacity(), prioridad por wire, overload flags, sync a clientes, cable rojo en CableRenderer.

Ver roadmap v0.7.15r2 para detalle completo de C2c, C4 y C2c-Test.

---

## Sprint 5 — Polish Técnico + Tooling + Base UI ⬜

Sin cambios respecto a roadmap v0.7.15r2.
Incluye: D1 (cull unificado), D2 (presets calidad), D3 (overlay debug), D4 (regresión), D5 (base interacción contextual).

---

## Sprint 6 — Expansión Controlada de Componentes ⬜

Sin cambios respecto a roadmap v0.7.15r2.
Componentes: Switch, Fusible, Sensor, Balance. Heredan de `LFPG_DeviceInteraction` (Sprint 5 D5).

---

## Dependencias (actualizado)

```
Sprint 1 (hardening)              ✅ v0.7.11
    │
    ▼
Sprint 2 (coherencia UX + server)  ✅ v0.7.12
    │
    ▼
Sprint 2.5 (gate QA + bugfixes)    ✅ v0.7.13-v0.7.14
    │
    ▼
Sprint 3 (persistencia)            ✅ v0.7.15
    │
    ▼
Hotfix v0.7.16 (audit fixes)       ✅ COMPLETADO
    │
    ▼
Sprint 4.1 (topología grafo)       ⬜ SIGUIENTE → v0.7.17-v0.7.18
    │
    ▼
Sprint 4.2 (propagación)           ⬜ v0.7.19-v0.7.20
    │
    ▼
Sprint 4.3 (modelo de carga)       ⬜ v0.7.21-v0.7.22
    │
    ▼
Sprint 5 (polish + tooling + UI)   ⬜
    │
    ▼
Sprint 6 (componentes)             ⬜
```

---

## Estimaciones de esfuerzo (actualizado)

| Sprint | Complejidad | Sesiones | Estado |
|--------|-------------|----------|--------|
| 1 | Baja | 1-2 | ✅ |
| 2 | Media-Alta | 1 | ✅ |
| 2.5 | Baja-Media | 2 | ✅ |
| 3 | Media | 2 | ✅ |
| Hotfix | Baja | 1 | ✅ |
| **4.1** | **Media** | **2-3** | **⬜ SIGUIENTE** |
| 4.2 | Media-Alta | 3-4 | ⬜ |
| 4.3 | Media-Alta | 3-4 | ⬜ |
| 5 | Media-Alta | 4-6 | ⬜ |
| 6 | Media-Alta | 5-8 | ⬜ |

---

## Reglas de Enforce Script (actualizado v0.7.16)

- No ternarios, no ++/--, variables con tipo explícito
- Bit-shift guardado, NaN guards (`val != val`), Cast + null check
- `#ifdef SERVER` para server-only, `SetSynchDirty()` tras sync vars
- Guardado atómico para JSON propios (Sprint 3 ✅)
- Cadena de migración para schema changes (Sprint 3 ✅)
- Complejidad algorítmica: preferir map O(1) sobre iteración O(N) para búsquedas en bulk (Hotfix ✅)
- String constants: centralizar literales repetidos en LFPG_Defines (Hotfix ✅, parcial)
- Read-only mode: no sobrescribir datos de versiones futuras (Hotfix ✅)

---

## Historial de versiones de este roadmap

| Versión | Fecha | Cambios principales |
|---------|-------|---------------------|
| v0.7.12 | — | Roadmap inicial post-Sprint 2 |
| v0.7.14 | — | Sprint 2.5 completado, fixes críticos |
| v0.7.15 | 2026-02-22 | Sprint 3 completado, Sprint 4 detallado |
| v0.7.15r2 | 2026-02-22 | Revisión externa: Sprint 4 particionado, D5 UI, hallazgos H1-H7 |
| **v0.7.16** | **2026-02-22** | **Hotfix completado (H1-H7), Sprint 4.1 siguiente** |
