# Auditoría independiente A/3 — Seguridad y seguridad de memoria

- **Proyecto:** spiral-pool-c (Fixed-Pool-C), C puro, en producción.
- **Worktree de auditoría:** `/tmp/opencode/audit-ind-A`
- **Commit auditado:** `f649fa283ed941462c8973bd223fb83f27e84e47` (HEAD al iniciar, 2026‑12‑16)
- **HEAD del repositorio al entregar:** `bffceff006b7c305ba322c38ddb2381d10391853` (movido por otra auditoría durante el trabajo). El patch entregado está rebasado sobre `bffceff`; A‑2 ya está corregido allí como AG‑01.
- **Rol:** auditor independiente A/3. No se confió en `BUG-HUNT-REPORT.md` ni en `AUDIT-*.md` previos: el código se leyó desde cero y los hallazgos se reprodujeron con PoCs propios.
- **Entorno:** Linux x86‑64, gcc 13.3.0, OpenSSL 3, libsodium, libsecp256k1, libmicrohttpd, json-c, libyaml, libpq, libzmq.

## Entregables

- `docs/AUDIT-INDEPENDENT-A.md` (este informe).
- `patches/audit-independent-A.patch` (A‑1 + test de regresión; aplicar con `git apply` sobre `bffceff`). A‑2 ya está corregido en `bffceff` (AG‑01) y no se repite en el patch.

## Metodología

1. Lectura completa de `src/*.c` y `src/*.h` (≈20 000 líneas) con foco adversarial: entrada hostil desde internet (líneas/JSON Stratum V1, frames/varints/hex/scripts/coinbase/plantillas SV2/Noise), memoria, cripto, secretos, TLS y claves.
2. Análisis estático con `gcc -fanalyzer` sobre `share.c`, `crypto.c`, `sv2_encoding.c`, `job.c`, `rpc.c`, `api.c`, `stratum.c`, `sv2_session.c`, `db.c`, `config.c`: sin diagnósticos.
3. Fuzz dirigido propio bajo ASan+UBSan+LSan (`/tmp/opencode/audit-ind-A-directed.c`, 2000 iteraciones) sobre: todos los codificadores/decodificadores SV2 (roundtrip, barrido de `cap` con canario, truncaciones, longitudes declaradas > reales), framing Noise en los límites de bloque (65519), validación de shares con cadenas/sizes/máscaras hostiles, máquina de estados SV2 (canales, jobs, submits, update/custom target/close), parser YAML con documentos hostiles, y bordes numéricos de `sp_target_from_bits`/`sp_difficulty_to_target`.
4. Fuzz nativo `--fuzz` con semillas nuevas (1, 2, 3, 42, 123456789, 987654321), 100 000 iteraciones cada una.
5. PoCs independientes para cada hallazgo (`/tmp/opencode/audit-ind-A-poc.c`) y verificación de que los tests de regresión fallan sobre el código sin parche y pasan con el parche.

## Resumen

| ID | Hallazgo | Severidad | Evidencia (archivo:línea, HEAD) | Fix | Test |
|----|----------|-----------|--------------------------------|-----|------|
| A‑1 | SV2 inserta siempre 8 bytes de extranonce2, pero la plantilla coinbase declara un push de `4 + extranonce2_size`. Con `extranonce2_size != 8` el scriptSig es inválido: los shares SV2 se aceptan pero el bloque encontrado es insumergible. | **Media** | `src/sv2_session.c:26-27`, `:513-521`, `:336-338`, `:630-632`; `src/job.c:991-997`, `:1033`; `src/config.c:1082-1085` | `patches/audit-independent-A.patch` (validación de config) | `tests/unit.c` (`test_config_ports`), PoC, servidor real con `extranonce2_size: 4` |
| A‑2 | El caché de midstate SHA‑256 se indexa por `(version, merkle)` pero no por `prevhash`, que forma parte del primer bloque de 64 bytes. Tras un reorg con igual merkle root y versión, se reutiliza un midstate viejo: hash incorrecto, share/bloque válido rechazado. | **Baja** | `src/share.c:138-160` (clave en `:145-148`), `src/share.h:44-55`, `src/crypto.c:317-330` | Ya corregido en `bffceff` (AG‑01); el patch entregado no lo repite | Regresión AG‑01 en `tests/unit.c`; PoC propio |
| A‑3 | Copias transitorias de secretos sin borrar: credenciales Basic del RPC (stack y heap) y claves DH/privadas del handshake Noise en stack. No se registran en logs (la redacción existe), pero quedan en memoria liberada. | **Baja** | `src/rpc.c:305-347`, `:554-561`; `src/sv2_noise.c:1208-1226`, `:1361-1365`; `src/sv2_noise.c:1382-1397`, `:1513-1518` | Recomendación (no parcheado) | Lectura de código |
| A‑4 | Amplificación RPC en la API: cada `GET /api/stats`, `/api/pool`, `/api/users` o `/api/blocks` recorre hasta 200 filas de bloques y hace un `getblockhash` por fila con estado pending/submitted. Con un nodo lento, 4 requests agotan los 4 hilos de la API durante horas. | **Baja** (DoS condicional) | `src/api.c:24`, `:256-285`, `:287-321`, `:371-398`; `src/rpc.c:283`, `:575-595` | Recomendación (caché/limite) | Inspección de código (inferencia cuantitativa, no medida end‑to‑end) |
| A‑5 | La API puede escuchar en `0.0.0.0` sin token (`api_token` vacío) y sin advertencia de configuración. Los endpoints son de lectura, pero exponen estado y disparan RPC al nodo. | **Info** | `src/config.c:661`, `:758-760`; `src/api.c:904-927`, `:1017-1031` | Recomendación | Inspección de código |
| A‑6 | Lecturas no sincronizadas de `pool->session_count` y `pool->live_sessions` en rutas de log (carrera de datos benigna según C11; no reproducida por TSAN). | **Info** | `src/stratum.c:1654-1655`, `:2289-2291` | Recomendación | TSAN no la reportó |

Ningún hallazgo de desbordamiento, underflow, UAF, double free ni leak fue encontrado por ASan/UBSan/LSan/TSAN en las rutas ejercitadas (ver «Gates»). Esto no equivale a «libre de bugs»: ver «Limitaciones».

## Detalle

### A‑1 (Media) — Extranonce2 de SV2 fijado a 8 bytes, inconsistente con la plantilla

**Hecho (código):**

- El camino SV2 usa un extranonce2 fijo de 8 bytes: `SP_SV2_STD_EXTRANONCE 12` (4 de en1 + 8 de en2) y `SP_SV2_EXT_EXTRANONCE 8` (`src/sv2_session.c:26-27`). El canal estándar guarda `prefix_len = 12` y el extendido `extranonce_size = 8` (`:513-521`); la validación usa `prefix+4` con 8 bytes (`:336-338`, `:630-631`) y el extendido exige `extranonce_len == 8` (`:632`).
- La plantilla coinbase, en cambio, se construye con un push de scriptSig igual a `4 + coin->extranonce2_size` (`src/job.c:991-997`, `:1033`), y `extranonce2_size` es configurable de 1 a 32 (`src/config.c:1082-1085`, `src/config.h:64`).

**Hecho (PoC):** con una plantilla equivalente a `extranonce2_size = 4` (push declarado `0x08`) el scriptSig queda así:

```
scriptSig length: 28; extranonce push declares 8 bytes; SV2 inserts 12 (en1 4 + en2 8)
bytes left after that push before script end: 4 (executed as opcodes; first is 0x44)
merkle root with 8-byte en2 differs from a consistent 4-byte one: 1
```

**Hecho (alcanzable en el servidor real):** con `extranonce2_size: 4` y `port_v2`, `sv2_client --extended` obtuvo `PASS share accepted`, y el pool registró `sv2 share accepted ... diff=1e-09` mientras repartía un extranonce de 12 bytes sobre un push de 8. Es decir: shares aceptados, bloque inválido.

**Inferencia (razonada):** un nodo rechazará el bloque por scriptSig/coinbase inválidos; el share aceptado nunca puede convertirse en bloque. La condición es de configuración (no ocurre con el valor por defecto 8), por eso severidad Media y no Alta.

**Fix aplicado:** `sp_config_validate` rechaza `stratum_v2_port != 0 && extranonce2_size != 8` con un error explícito. Es la corrección conservadora: hacer que SV2 derive todos sus tamaños de `coin->extranonce2_size` requiere rediseñar prefix/extranonce (el campo `extranonce_prefix` SV2 es `B0_32`) y no se justifica dentro de una auditoría.

**Test:** `test_config_ports` en `tests/unit.c` comprueba que la configuración con `port_v2` + `extranonce2_size: 4` es rechazada y que con 8 sigue siendo válida. Verificado que el test falla contra el `config.c` sin parche.

### A‑2 (Baja) — Clave incompleta del caché de midstate

**Hecho (código):** `share_header_hash` reutiliza el midstate si `version` y `merkle` coinciden (`src/share.c:145-148`). El midstate cubre los primeros 64 bytes del header, que incluyen `version` (4), `prevhash` (32) y `merkle[0..28)` (`src/crypto.c:317-330`). `prevhash` no forma parte de la clave; el caché sobrevive a cambios de job (`merkle_valid` se invalida por `job_id`/`seq`, el midstate no).

**Hecho (PoC):** dos jobs con el mismo merkle root y versión pero distinto prevhash:

```
merkle equal for both jobs: 1
cached hash (job B): 175e7bd0e22b84e84c0181371d4070bb1202efff94dac3d4026a7f764a61fd7e
fresh  hash (job B): 4a29c1bf5888d68a4c628c0ea191add5d282abe2c0b25eaf4e9ad75541f4b8e1
stale midstate reused: YES (wrong hash)
```

**Inferencia:** ocurre en un reorg que reemplaza el bloque previo conservando mempool, coinbase (misma altura/recompensa/dirección) y versión. El hash erróneo puede rechazar un share/bloque válido (pérdida de recompensa) o, con probabilidad ~target/2²⁵⁶, aceptar uno inválido. Severidad Baja por la rareza, pero el impacto es una pérdida silenciosa.

**Estado:** reportado contra `f649fa2`. Mientras se hacía esta auditoría, otra auditoría lo encontró por separado y lo corrigió en `bffceff` (AG‑01, mismo enfoque: añadir `mid_prevhash` a la clave). Confirmación independiente; el patch entregado ya no lo repite.

**Test:** la regresión AG‑01 en `tests/unit.c` y mi PoC (arriba) cubren el caso.

### A‑3 (Baja) — Secretos transitorios no borrados

**Hecho (código):** `http_request` construye `auth` y `auth_b64` en stack y un `req` en heap con `Authorization: Basic ...`; el buffer se libera sin `OPENSSL_cleanse` (`src/rpc.c:305-347`, `:554-561`). En el handshake Noise, `e_priv`, `dh`, `key1`/`key2` y el `struct sym_state ss` (con la clave de transporte) quedan en stack al retornar (`src/sv2_noise.c:1208-1226`, `:1361-1365`; cliente en `:1382-1397`, `:1513-1518`). Solo `s_priv` del act3 y las claves de `struct sp_sv2_keys` se borran.

**No es**: fuga de credenciales a logs (la redacción de `rpc.c:387-404` y la sanitización de logs existen y se verificaron) ni a disco. Es residuo en memoria.

**Recomendación:** `OPENSSL_cleanse`/`sodium_memzero` de esos buffers al salir. No se parcheó para no ampliar el diff de una auditoría con cambios no funcionales.

### A‑4 (Baja, DoS condicional) — Amplificación RPC desde la API

**Hecho (código):** `blocks_array_json` recorre hasta 200 filas de `sp_db_recent_blocks` y llama `classified_block_status` por fila, que hace `sp_rpc_call("getblockhash")` para estados pending/submitted (`src/api.c:287-321`, `:256-285`); `panel_pool_json` hace lo mismo (`:371-398`). La API tiene 4 hilos (`:24`) y cada RPC tiene timeout de 20 s con hasta 3 intentos (`src/rpc.c:283`, `:575-595`).

**Inferencia:** con el nodo lento, un solo request puede ocupar un hilo durante ~200×20 s; 4 requests agotan la API. No se midió end‑to‑end (se declara como inferencia). Mitigación: cachear la clasificación por altura/hash o limitar las filas consultadas al nodo por request.

### A‑5 (Info) — API sin token en interfaz pública

**Hecho:** el bind por defecto es `127.0.0.1` (`src/config.c:661`), pero se acepta `0.0.0.0` (`src/api.c:1017-1031`) y `api_token` es opcional (`src/config.c:758-760`); con token vacío `token_ok` autoriza todo (`src/api.c:904-927`). Recomendación: advertir o rechazar la combinación bind público + sin token.

### A‑6 (Info) — Lecturas no sincronizadas en logs

`pool->session_count` se imprime en `loop_accept` sin `sessions_lock` (`src/stratum.c:1654-1655`) y `live_sessions` se lee tras soltar el lock en `sp_pool_stop` (`:2289-2291`). Son carreras de datos benignas (solo logs); TSAN no las reportó en los tests. Se registran por transparencia, no por impacto.

## Superficies revisadas sin hallazgo explotable

- **Stratum V1:** parser de líneas con buffer de `SP_MAX_LINE+1`, límite antes de escribir, línea sobredimensionada, slowloris, JSON estricto, profundidad limitada por json-c, ids ecoados, params de tipos hostiles, en2/ntime/nonce/version_bits de longitud y contenido arbitrarios, rate limit y bans.
- **SV2/Noise:** header de 24 bits con tope 1 MiB, checks `cap` antes de desencriptar payloads multibloque, rechazo de longitudes declaradas > reales, decodificadores con `r_bytes` que valida `n > len - pos` sin underflow, `b0_32`/`b0_64k` acotados, handshake NX con claves efímeras, certificado firmado y verificado, nonces AEAD por bloque, `sodium_memzero` de claves del canal.
- **Cripto/consenso:** `sp_target_from_bits` (exponente/mantisa/overflow), `sp_target_meets` (orden de bytes), `sp_difficulty_to_target` (extremos double, denormales, NaN/Inf), `sp_script_num_push` (BIP34), `sp_build_coinbase` (overflow de `size_t` y canarios), merkle branches, witness coinbase, prevhash endianness, versión BIP320 OR.
- **Empleo de memoria:** ring de sesiones con refcount, UAF en cierre de canales SV2, tabla de canales dispersa, cola DB acotada, `db_wctx` reutilizado por un solo writer, buffers de la API por request.
- **Secretos/TLS:** verificación TLS del RPC (on/off con aviso), O_NOFOLLOW y límites de tamaño en el dashboard, token comparado con `CRYPTO_memcmp`, claves SV2 creadas con 0600 y directorio 0700, token de autoridad base58check.

## Gates

Todos ejecutados en `/tmp/opencode/audit-ind-A-final` (`bffceff` + parche A‑1 aplicado).

| Gate | Resultado |
|------|-----------|
| `make` | **OK** — compila `build/spiral-pool` con `-Wall -Wextra -Werror`, hardening (`-fstack-protector-strong`, `_FORTIFY_SOURCE=3`, PIE, RELRO). |
| `make test` | **OK** (exit 0) — unit, prop, sv2_channel, sv2_timeout, dbq, db_test (PostgreSQL temporal en `/tmp`) y todas las suites Python. |
| `make test-asan` | **OK** (exit 0) — ASan+UBSan+LSan sobre prop_test, dbq, db y las suites Python; sin reportes de sanitizadores. |
| `make fuzz` | **OK** — `--fuzz 100000 --seed 1`: `crashes=0`. Semillas extra 2, 3, 42, 123456789, 987654321: todas `crashes=0` (600 000 iteraciones en total). |
| `make tsan` | **OK** (exit 0) — dbq, db_test, tsan_stress y sv2_test bajo ThreadSanitizer; sin advertencias (`PASS no ThreadSanitizer reports`). |

Log completo: `/tmp/opencode/audit-ind-A-final2-gates.log` (449 `PASS`). Los mismos gates se corrieron también en el worktree original sobre `f649fa2` (antes de los parches y con A‑1+A‑2 aplicados): pasaron en ambos casos, el parche no cambió el resultado de ninguno.

Además: fuzz con semillas 2, 3, 42, 123456789, 987654321 (100 000 iteraciones cada una) y harness dirigido propio bajo ASan/UBSan/LSan (2000 iteraciones sobre `f649fa2`+parches, 150 sobre la base final `bffceff`+A‑1; ambas sin errores).

## Limitaciones

- Auditoría de una revisión fija (`f649fa2`); los cambios sin commitear de otros auditores en el árbol principal no se auditaron.
- El fuzz nativo usa corpus fijo; el harness dirigido cubre los decodificadores y la máquina de estados SV2, pero no agota el espacio de estados del handshake Noise.
- La severidad de A‑4 es inferencia de código, no una medición de agotamiento con nodo lento.
- No se dispone de nodo real ni de la DB de producción: las pruebas usan plantillas estáticas, nodo mock, cluster PostgreSQL temporal en `/tmp` y `socketpair`.
- «Sin hallazgos» en las rutas ejercitadas no significa «libre de bugs»: significa que no se encontró un error reproducible con las técnicas usadas.
