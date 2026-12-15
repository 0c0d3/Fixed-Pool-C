# Evidencia - Track AD: escritura asíncrona en batch a PostgreSQL

Fecha: 2026-12-15. Host: Ubuntu 24.04, gcc 13.3, PostgreSQL 16.16 efímero
levantado por `tests/db_test.sh` en `/tmp/opencode` (nunca la DB de producción).

Los `.log` de esta carpeta quedan locales (`.gitignore` ignora `*.log`); este
README es el índice de lo que contienen.

| Archivo | Contenido |
|---|---|
| `build-final.log` | `make all` + `unit_tests` + `dbq_test` + `db_test` + `bench` con `-Werror` |
| `test-final.log` | `make test` completo (unit, dbq, integración Stratum/SV2/API, `db_test.sh` contra Postgres efímero) |
| `test-asan.log` | `make test-asan` (ASan+UBSan, incluye `dbq_test` y `db_test` contra Postgres) |
| `tsan.log` | `make tsan` (`dbq_test`, `db_test` con el hilo escritor real, stress Stratum/SV2) |
| `fuzz.log` | `make fuzz`: 100 000 iteraciones, `crashes=0` |
| `bench.log` | `make bench` (share_validate / sha256d) |

Mediciones de throughput síncrono vs. asíncrono: líneas `db_test:` dentro de
`test-final.log` y tabla en `RESULT.md` (sección "Escritura asíncrona en batch
a PostgreSQL").
