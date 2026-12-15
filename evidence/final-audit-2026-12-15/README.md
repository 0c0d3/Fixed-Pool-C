# Evidencia - Tercera pasada: auditoría fina final (2026-12-15)

Base: `e8455e8` (cola async de DB). Host: Ubuntu 24.04, gcc 13.3,
PostgreSQL 16 efímero levantado por `tests/db_test.sh` (nunca la DB de
producción), Go 1.26.1 con el módulo de referencia en `/tmp/opencode/go-ref`.

Los `.log` quedan locales (`.gitignore` ignora `*.log`); este README es el
índice de lo que contienen.

| Archivo | Contenido |
|---|---|
| `diff-seed-{1,7,23,42,99}.log` | `make diff` con 400 templates aleatorios por seed: C vs Go, `mismatching_fields=0` en las 5 |
| `diff-asan.log` | `make diff-asan`: 200 casos bajo ASan+UBSan+LSan, 0 diferencias y 0 reports |
| `test.log` | `make test` completo (unit, property, dbq, integración Stratum/SV2/API, `db_test.sh` contra Postgres efímero) |
| `test-asan.log` | `make test-asan` (ASan+UBSan+LSan, incluye `prop_test`, `dbq_test` y `db_test`) |
| `tsan.log` | `make tsan` (`dbq_test`, `db_test` con el hilo escritor real, stress Stratum/SV2): sin reports |
| `fuzz.log` | `make fuzz`: 100 000 iteraciones, `crashes=0` |
| `bench.log` | `make bench` (share_validate / sha256d) |

El detalle de los hallazgos (SP-23..SP-26), del harness diferencial y de los
riesgos residuales que quedan está en `BUG-HUNT-REPORT.md` (pasada 3) y
`RESULT.md` (sección "Tercera pasada").
