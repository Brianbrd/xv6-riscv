# Reporte de Implementación y Evaluación de MLFQ en XV6 (RISC-V)

## 1. Integrantes y contribuciones

- **Brian Rodríguez** *(trabajo individual)*:
  - Configuración del entorno en Google Cloud Shell, creación de la rama `MLFQ` y registro de versiones base.
  - Implementación de la selección de planificador (`SCHEDULER=RR|MLFQ`) y trazas (`TRACE=0|1`) en el `Makefile`.
  - Diseño e implementación del planificador MLFQ en el kernel (`Q0`, `Q1`, `Q2`, contadores de quantum, descensos, rotación en `Q2`, bloqueo/despertar, desalojo por prioridad y *priority boost* cada 100 ticks).
  - Integración de `user/mlfqtest.c`, instrumentación de trazas y medición de tiempo en el sistema.
  - Calibración (`base=600`), captura de los 4 logs de evidencia, análisis comparativo entre RR y MLFQ, redacción del reporte y sustentación.

---

## 2. Entorno y versiones

| Componente | Detalle |
|---|---|
| Repositorio oficial de referencia | `https://github.com/mit-pdos/xv6-riscv` |
| Commit base oficial de XV6 | `fa2ddcb7ca87a77af579380a6eafd5aff163b44f` (`usertests: bound the zero-length pipe read regression test`) |
| Repositorio de entrega | `https://github.com/Brianbrd/xv6-riscv` (rama `MLFQ`) |
| Entorno de trabajo | Google Cloud Shell — Ubuntu 24.04.5 LTS (`Linux 6.18.66+ x86_64`) |
| Emulador QEMU | `QEMU emulator version 8.2.2 (Debian 1:8.2.2+ds-0ubuntu1.20)` |
| Compilador cruzado RISC-V | `riscv64-linux-gnu-gcc (Ubuntu 13.3.0-6ubuntu2~24.04.2) 13.3.0` |
| Control de versiones | `git version 2.43.0` |
| Configuración de CPU virtual | `CPUS=1` en todas las demostraciones y mediciones |

> El hash del commit final se entrega fuera de este archivo (en el medio de entrega), una vez incorporados el reporte, las evidencias y el enlace al video.

---

## 3. Reglas y parámetros

| Cola | Prioridad | Quantum (presupuesto acumulado de CPU) | Acción al agotar el quantum |
|---|---|---|---|
| `Q0` | Alta | 5 ticks de CPU | Desciende al final de `Q1` y reinicia contador a `0` |
| `Q1` | Media | 10 ticks de CPU | Desciende al final de `Q2` y reinicia contador a `0` |
| `Q2` | Baja | 15 ticks de CPU | Permanece en `Q2`, rota al final de `Q2` y reinicia contador a `0` |

Correspondencia con las reglas de la sección 3 del enunciado:

1. **Contabilización real (3.1):** `p->ticks_used` solo incrementa cuando `p` está `RUNNING` al atender una interrupción de temporizador. El tiempo `RUNNABLE` o `SLEEPING` no consume quantum. Un tick no produce `yield()` automático bajo MLFQ.
2. **Ingreso y selección (3.2):** Todo proceso nuevo (`userinit()` y `kfork()`) ingresa al final de `Q0` con `queue = 0` y `ticks_used = 0` (sin heredar prioridad ni consumo del padre). `scheduler()` siempre elige el frente de la cola no vacía de mayor prioridad (`Q0 -> Q1 -> Q2`), aplicando Round Robin dentro de cada cola.
3. **Agotamiento y descenso (3.3):** Al llegar a `5`, `10` o `15` ticks acumulados, el proceso pasa al final de `Q1` (desde `Q0`), al final de `Q2` (desde `Q1`) o rota al final de `Q2` (desde `Q2`), reiniciando `ticks_used = 0`.
4. **Bloqueo, despertar, cesión voluntaria y `exec` (3.4):** Al bloquearse (`sleep()`), el proceso conserva `queue` y `ticks_used` y no pertenece a las colas de listos. Al despertar (`wakeup()` o `kkill()`), vuelve al final de su misma cola con el presupuesto restante. En `yield()` voluntario conserva nivel y consumo y vuelve al final de su cola. `kexec()` no reinicia estos datos.
5. **Prevención de inanición — *priority boost* cada 100 ticks (3.5):** Cada `100` ticks desde el arranque, se reconstruye `Q0` concatenando las antiguas `Q0`, `Q1` y `Q2` en ese orden (conservando el orden relativo interno), se añade al final al proceso `RUNNING` (tras contabilizar primero su tick y sin aplicar descenso en ese mismo tick), se reinician todos a `queue = 0` y `ticks_used = 0` y se vuelve a seleccionar proceso. Los procesos `SLEEPING` no participan y conservan sus datos.
6. **Desalojo por prioridad (3.6):** Si en una interrupción de temporizador hay un proceso listo en una cola de mayor prioridad (`i < p->queue`) y no hubo boost ni vencimiento de quantum, el proceso en ejecución conserva `queue` y `ticks_used`, se reinserta al **frente** de su cola (`mlfq_push_front_locked`) y cede la CPU. Un proceso de igual prioridad no interrumpe su quantum.

---

## 4. Diseño e implementación

### 4.1. Archivos modificados y nuevos

No se agregaron archivos nuevos en `kernel/`. La gestión del ciclo de vida de procesos (`allocproc`, `freeproc`, `userinit`, `kfork`, `kexit`, `scheduler`, `yield`, `sleep`, `wakeup`, `kkill`) reside en `kernel/proc.c` y opera directamente sobre `struct proc` y sus locks internos; mantener las colas MLFQ y la instrumentación ahí evita fragmentación innecesaria y conserva limpio el árbol del kernel.

| Archivo | Estado | Finalidad |
|---|---|---|
| [Makefile](Makefile) | Modificado | Añade `SCHEDULER` (`RR` por defecto, acepta `RR`/`MLFQ`, error en valores inválidos), `TRACE` (`0` por defecto, acepta `0`/`1`) y `$U/_mlfqtest` en `UPROGS`. |
| [kernel/proc.h](kernel/proc.h) | Modificado | Agrega `t_creacion` y `t_terminacion` (comunes) y, bajo `#ifdef SCHED_MLFQ`, `queue`, `ticks_used`, `qnext` e `in_queue`. |
| [kernel/defs.h](kernel/defs.h) | Modificado | Declara `void mlfq_tick(void);`. |
| [kernel/main.c](kernel/main.c) | Modificado | Imprime al arrancar el planificador activo, el modo de trazas y, para MLFQ, sus parámetros (`Q0=5, Q1=10, Q2=15, boost=100`). |
| [kernel/trap.c](kernel/trap.c) | Modificado | En `usertrap()` y `kerneltrap()`, ante `which_dev == 2`, llama a `mlfq_tick()` en `MLFQ` o mantiene `yield()` en `RR`. |
| [kernel/proc.c](kernel/proc.c) | Modificado | Implementa las colas `mlfq_q[3]`, `mlfq_tick()`, `mlfq_boost_queues_locked()`, `read_ticks_safe()`, selección en `scheduler()`, trazas `TRACE=1` y resumen `SUMMARY`. |
| [user/mlfqtest.c](user/mlfqtest.c) | Nuevo | Carga intensiva en CPU con tres hijos en proporción `1:2:4` y liberación conjunta mediante tubería (`pipe`) de 3 bytes. |

### 4.2. Estructuras, funciones y sincronización

- **`struct mlfq_queue`** (`head`, `tail`, `count`): lista enlazada intrusiva con `p->qnext` para operaciones O(1): `mlfq_push_back_locked`, `mlfq_push_front_locked` (desalojo), `mlfq_pop_front_locked`, `mlfq_pop_highest_locked` y `mlfq_has_higher_locked`.
- **`mlfq_boost_queues_locked()`**: drena `Q0`, `Q1` y `Q2` en un arreglo temporal estático `mlfq_boost_tmp[NPROC]` (protegido por `mlfq_lock`, sin sobrecargar la pila del kernel) y reconstruye `Q0` en el orden exacto `Q0 + Q1 + Q2`.
- **Jerarquía estricta de locks (`wait_lock / tickslock -> p->lock -> mlfq_lock`):** `mlfq_lock` es un *leaf lock* puro: mientras se mantiene nunca se adquiere otro spinlock ni se llama a `sched()` o `printk()`. Antes de `sched()` solo permanece tomado `p->lock` (`mycpu()->noff == 1`).
- **`read_ticks_safe()`:** verifica `holding(&tickslock)` con interrupciones deshabilitadas para evitar re-adquisición recursiva cuando `clockintr()` invoca `wakeup(&ticks)`.
- **Invariante `p->in_queue`:** impide inserciones duplicadas y asegura que `Q0 U Q1 U Q2` coincida siempre con el conjunto de procesos `RUNNABLE`.

---

## 5. Compilación y ejecución

### 5.1. Selección del planificador y rechazo de valores inválidos

En [Makefile](Makefile), `SCHEDULER` usa `RR` por defecto y `TRACE` usa `0`. Un valor no reconocido detiene la construcción con mensaje claro:

```bash
make kernel/kernel SCHEDULER=INVALID
```

Salida real:

```text
Makefile:89: *** Error: SCHEDULER='INVALID' no reconocido. Valores validos: RR o MLFQ.  Stop.
```

### 5.2. Comandos de reproducción (`CPUS=1`)

```bash
# Trazas detalladas MLFQ (TRACE=1)
make clean
make qemu CPUS=1 SCHEDULER=MLFQ TRACE=1 2>&1 | tee evidencias/evidencia_mlfq.log

# Trazas detalladas RR (TRACE=1)
make clean
make qemu CPUS=1 SCHEDULER=RR TRACE=1 2>&1 | tee evidencias/evidencia_rr.log

# Tiempos limpios MLFQ (TRACE=0)
make clean
make qemu CPUS=1 SCHEDULER=MLFQ TRACE=0 2>&1 | tee evidencias/tiempos_mlfq.log

# Tiempos limpios RR (TRACE=0)
make clean
make qemu CPUS=1 SCHEDULER=RR TRACE=0 2>&1 | tee evidencias/tiempos_rr.log
```

Dentro de XV6 (`$ `), ejecutar en cada sesión `mlfqtest 600` y al volver al prompt `$ ` salir con `Ctrl-a` seguido de `x`.

### 5.3. Identificación del planificador activo en el arranque

- **MLFQ:** `scheduler: MLFQ (queues=3, Q0=5, Q1=10, Q2=15, boost=100, trace=1)`
- **RR:** `scheduler: RR (trace=0)`

---

## 6. Prueba

### 6.1. Objetivo, programa y calibración

Se integró [user/mlfqtest.c](user/mlfqtest.c) (tres hijos en proporción `1:2:4` liberados mediante 3 bytes en `pipe`) con `CPUS=1`.

- **Calibración con `base=100`:** la prueba completa tardó 38 ticks (`tick=179->217`); los trabajos 1 y 2 finalizaron antes de llegar a `Q2` y no hubo rotación de 15 ticks en `Q2`.
- **Parámetro definitivo `base=600` (`600`, `1200` y `2400` unidades):** los tres hijos alcanzan `Q2`, rotan en `Q2` agotando su quantum de 15 ticks y reciben recuperaciones de prioridad. Se utilizó exactamente `mlfqtest 600` en RR y MLFQ.

### 6.2. Resultado observado y verificación de reglas (MLFQ)

En [evidencias/evidencia_mlfq.log](evidencias/evidencia_mlfq.log), el padre `pid=3` creó a: Trabajo 1 (`pid=4`, `600`), Trabajo 2 (`pid=5`, `1200`) y Trabajo 3 (`pid=6`, `2400`).

1. **Alternancia entre hijos de igual prioridad:**
   - *Esperado:* ingreso a `Q0` con `used=0` y turnos FIFO de 5 ticks en `Q0`.
   - *Observado:*

```text
tick=377 policy=MLFQ pid=4 event=CREATE from=NA to=Q0 used=0 reason=FORK
tick=377 policy=MLFQ pid=5 event=CREATE from=NA to=Q0 used=0 reason=FORK
tick=377 policy=MLFQ pid=6 event=CREATE from=NA to=Q0 used=0 reason=FORK
tick=378 policy=MLFQ pid=3 event=BLOCK from=Q0 to=Q0 used=2 reason=SLEEP
tick=378 policy=MLFQ pid=4 event=DISPATCH from=Q0 to=Q0 used=0 reason=SCHEDULE
tick=383 policy=MLFQ pid=4 event=DEMOTE from=Q0 to=Q1 used=5 reason=QUANTUM
tick=383 policy=MLFQ pid=5 event=DISPATCH from=Q0 to=Q0 used=0 reason=SCHEDULE
tick=388 policy=MLFQ pid=5 event=DEMOTE from=Q0 to=Q1 used=5 reason=QUANTUM
tick=388 policy=MLFQ pid=6 event=DISPATCH from=Q0 to=Q0 used=0 reason=SCHEDULE
tick=393 policy=MLFQ pid=6 event=DEMOTE from=Q0 to=Q1 used=5 reason=QUANTUM
```

   - *Conclusión:* **se cumple**. Los tres hijos alternan en `Q0` (`4 -> 5 -> 6`) consumiendo 5 ticks cada uno.

2. **Descenso `Q0 -> Q1` y `Q1 -> Q2` para cada hijo:**
   - *Esperado:* cada hijo desciende `Q0->Q1` al consumir 5 ticks y `Q1->Q2` al consumir 10 ticks.
   - *Observado:*

```text
tick=405 policy=MLFQ pid=5 event=DEMOTE from=Q0 to=Q1 used=5 reason=QUANTUM
tick=410 policy=MLFQ pid=6 event=DEMOTE from=Q0 to=Q1 used=5 reason=QUANTUM
tick=415 policy=MLFQ pid=4 event=DEMOTE from=Q0 to=Q1 used=5 reason=QUANTUM
tick=415 policy=MLFQ pid=5 event=DISPATCH from=Q1 to=Q1 used=0 reason=SCHEDULE
tick=425 policy=MLFQ pid=5 event=DEMOTE from=Q1 to=Q2 used=10 reason=QUANTUM
tick=425 policy=MLFQ pid=6 event=DISPATCH from=Q1 to=Q1 used=0 reason=SCHEDULE
tick=435 policy=MLFQ pid=6 event=DEMOTE from=Q1 to=Q2 used=10 reason=QUANTUM
tick=435 policy=MLFQ pid=4 event=DISPATCH from=Q1 to=Q1 used=0 reason=SCHEDULE
tick=445 policy=MLFQ pid=4 event=DEMOTE from=Q1 to=Q2 used=10 reason=QUANTUM
```

   - *Conclusión:* **se cumple** para los tres hijos (`pid=4`, `pid=5` y `pid=6`), verificando presupuestos de 5 y 10 ticks y reinicio de contador.

3. **Rotación por agotamiento de quantum en `Q2` (15 ticks):**
   - *Esperado:* al consumir 15 ticks en `Q2`, permanece en `Q2`, rota al final y reinicia `used=0`.
   - *Observado:*

```text
tick=445 policy=MLFQ pid=5 event=DISPATCH from=Q2 to=Q2 used=0 reason=SCHEDULE
tick=460 policy=MLFQ pid=5 event=OUT from=Q2 to=Q2 used=15 reason=QUANTUM
tick=460 policy=MLFQ pid=6 event=DISPATCH from=Q2 to=Q2 used=0 reason=SCHEDULE
tick=475 policy=MLFQ pid=6 event=OUT from=Q2 to=Q2 used=15 reason=QUANTUM
tick=475 policy=MLFQ pid=4 event=DISPATCH from=Q2 to=Q2 used=0 reason=SCHEDULE
```

   - *Conclusión:* **se cumple** (`pid=5` rota en `tick=460` y `495`; `pid=6` en `tick=475, 542, 557, 572, 587`).

4. **Recuperación de prioridad (*priority boost*) cada 100 ticks y exclusión de bloqueados:**
   - *Esperado:* listos pasan a `Q0` en orden `Q0+Q1+Q2`, el `RUNNING` pasa al final de `Q0`, se reinicia `used=0`, se vuelve a despachar y los `SLEEPING` no participan.
   - *Observado (`tick=400` y `tick=500`):*

```text
tick=400 policy=MLFQ pid=5 event=BOOST from=Q1 to=Q0 used=0 reason=BOOST_READY
tick=400 policy=MLFQ pid=6 event=BOOST from=Q1 to=Q0 used=0 reason=BOOST_READY
tick=400 policy=MLFQ pid=4 event=BOOST from=Q1 to=Q0 used=7 reason=BOOST_RUN
tick=400 policy=MLFQ pid=4 event=OUT from=Q1 to=Q0 used=7 reason=BOOST
tick=400 policy=MLFQ pid=5 event=DISPATCH from=Q0 to=Q0 used=0 reason=SCHEDULE
```

```text
tick=500 policy=MLFQ pid=5 event=BOOST from=Q2 to=Q0 used=0 reason=BOOST_READY
tick=500 policy=MLFQ pid=6 event=BOOST from=Q2 to=Q0 used=5 reason=BOOST_RUN
tick=500 policy=MLFQ pid=6 event=OUT from=Q2 to=Q0 used=5 reason=BOOST
tick=500 policy=MLFQ pid=5 event=DISPATCH from=Q0 to=Q0 used=0 reason=SCHEDULE
```

   Además, el padre `pid=3` (bloqueado desde `tick=378` con `used=2`) no fue afectado por los boosts y despertó en `tick=480` y `517` conservando `Q0` y `used=2`.
   - *Conclusión:* **se cumple** (reglas 3.5 y 3.4).

5. **Terminación de los tres hijos:**
   - *Esperado:* los tres hijos terminan y el padre recoge sus salidas en `wait()`.
   - *Observado:*

```text
tick=480 policy=MLFQ pid=4 event=EXIT from=Q2 to=NA used=5 reason=EXIT
SUMMARY policy=MLFQ pid=4 name=mlfqtest t_creacion=377 t_terminacion=480 tiempo_sistema=103
tick=517 policy=MLFQ pid=5 event=EXIT from=Q1 to=NA used=7 reason=EXIT
SUMMARY policy=MLFQ pid=5 name=mlfqtest t_creacion=377 t_terminacion=517 tiempo_sistema=140
tick=595 policy=MLFQ pid=6 event=EXIT from=Q2 to=NA used=8 reason=EXIT
SUMMARY policy=MLFQ pid=6 name=mlfqtest t_creacion=377 t_terminacion=595 tiempo_sistema=218
SUMMARY policy=MLFQ pid=3 name=mlfqtest t_creacion=376 t_terminacion=595 tiempo_sistema=219
```

   - *Conclusión:* **se cumple**. Los últimos turnos son menores al quantum por `EXIT` (`used=5, 7, 8`).

### 6.3. Verificación en RR y enlaces a logs completos

En [evidencias/evidencia_rr.log](evidencias/evidencia_rr.log) se registraron `0` eventos `DEMOTE`, `0` eventos `BOOST` y `223` salidas `OUT from=NA to=NA used=0 reason=TIMER`, alternando 1 tick por turno (`pid=4 -> 5 -> 6`).

- [evidencias/evidencia_mlfq.log](evidencias/evidencia_mlfq.log)
- [evidencias/evidencia_rr.log](evidencias/evidencia_rr.log)
- [evidencias/tiempos_mlfq.log](evidencias/tiempos_mlfq.log)
- [evidencias/tiempos_rr.log](evidencias/tiempos_rr.log)

---

## 7. Comparación con RR

### 7.1. Puntos de medición

En ambas políticas se usaron los mismos puntos en [kernel/proc.c](kernel/proc.c):
- `t_creacion`: tick en `kfork()` antes de marcar `RUNNABLE`.
- `t_terminacion`: tick al iniciar `kexit()`, antes de imprimir `SUMMARY` y pasar a `ZOMBIE`.
- `tiempo_sistema = t_terminacion - t_creacion`.

Las mediciones comparativas se tomaron con `TRACE=0` para eliminar el costo de imprimir cientos de líneas de trazas (en RR, `TRACE=1` elevó el tiempo de Trabajo 3 de `213` a `222` ticks, ~4 % de sobrecosto). Aun con `TRACE=0`, la impresión mínima de `SUMMARY` y la virtualización en Cloud Shell pueden introducir pequeñas variaciones.

### 7.2. Ticks registrados y tabla comparativa (`TRACE=0`, `CPUS=1`, `base=600`)

En [evidencias/tiempos_mlfq.log](evidencias/tiempos_mlfq.log) se registraron **dos ejecuciones consecutivas** (`pid=4,5,6` y `pid=8,9,10`); se reportan ambas junto con su promedio aritmético sin descartar ninguna:

| Política / Ejecución | Trabajo 1 (`600`) | Trabajo 2 (`1200`) | Trabajo 3 (`2400`) |
|---|---|---|---|
| **RR** (`tiempos_rr.log`, `pid=4,5,6`) | `434 -> 527` (**93** ticks) | `434 -> 587` (**153** ticks) | `434 -> 647` (**213** ticks) |
| **MLFQ Ejec. 1** (`tiempos_mlfq.log`, `pid=4,5,6`) | `93 -> 170` (**77** ticks) | `93 -> 244` (**151** ticks) | `93 -> 307` (**214** ticks) |
| **MLFQ Ejec. 2** (`tiempos_mlfq.log`, `pid=8,9,10`) | `625 -> 706` (**81** ticks) | `625 -> 779` (**154** ticks) | `625 -> 840` (**215** ticks) |

| Trabajo | Unidades de cálculo | Tiempo en el sistema RR (ticks) | Tiempo en el sistema MLFQ (ticks, prom. 2 ejec.) | Diferencia MLFQ − RR (ticks) |
|---:|---:|---:|---:|---:|
| 1 | `600` (`base`) | `93` | `79.0` *(77 y 81)* | **−14.0** *(−16 y −12)* |
| 2 | `1200` (`2 × base`) | `153` | `152.5` *(151 y 154)* | **−0.5** *(−2 y +1)* |
| 3 | `2400` (`4 × base`) | `213` | `214.5` *(214 y 215)* | **+1.5** *(+1 y +2)* |

### 7.3. Análisis de resultados

- **RR simétrico:** con quantum de 1 tick, los tres hijos comparten la CPU en partes iguales (`1/3`, luego `1/2`, luego `1`). Como `600` unidades equivalen a ~`30.5–31` ticks de CPU, los tiempos siguen exactamente `3 × 31 ≈ 93`, `93 + 60 = 153` y `153 + 60 = 213`.
- **Ventaja de MLFQ en Trabajo 1 (−14.0 ticks):** al ejecutar por bloques crecientes de `5`, `10` y `15` ticks en orden FIFO, el trabajo más corto completa su cálculo antes de esperar el entrelazado tick a tick con Trabajo 2 y Trabajo 3.
- **Sensibilidad a la fase del *boost*:** cuando un `BOOST` ocurre mientras Trabajo 1 está en ejecución (como en `evidencia_mlfq.log` en `tick=400`), este pasa al final de `Q0` detrás de los otros dos hijos, aumentando su tiempo de respuesta frente al caso donde el boost ocurre en otro instante.
- **Tiempo total equivalente (Trabajo 3: `213` vs `214.5` ticks):** en 1 CPU virtual con tres procesos 100 % intensivos en CPU sin E/S, el trabajo total es constante (`4200` unidades) y la CPU nunca queda ociosa, por lo que el tiempo total de terminación es prácticamente idéntico (< 1 % de diferencia).

---

## 8. Limitaciones y problemas conocidos

- **Alcance de la prueba:** `mlfqtest` evalúa solo cargas intensivas en CPU en `CPUS=1`; no caracteriza cargas interactivas ni de E/S ni demuestra ausencia general de inanición.
- **Reglas verificadas por inspección de código:** el desalojo por mayor prioridad con reinserción al frente (`mlfq_push_front_locked`), `yield()` voluntario, la preservación en `kexec()` y el despertar en `kkill()` fueron verificados en [kernel/proc.c](kernel/proc.c) y [kernel/exec.c](kernel/exec.c), ya que los hijos CPU-bound descienden juntos sin ser interrumpidos por procesos interactivos (el padre `pid=3` solo despierta tras `kexit()`). Por el contrario, bloqueo/despertar con conservación de `used` y exclusión del boost sí se verificaron en ejecución sobre `pid=3`.
- **Entorno virtualizado e instrumentación mínima:** la impresión de `SUMMARY` y la variabilidad de QEMU en Cloud Shell generan pequeñas diferencias (±1–4 ticks). Además, la regla `check-qemu-version` del `Makefile` original emite el aviso no bloqueante `bc: command not found` por ausencia del paquete `bc` en Cloud Shell.

---

## 9. Referencias y herramientas utilizadas

- **Repositorio oficial XV6 RISC-V:** <https://github.com/mit-pdos/xv6-riscv> (commit `fa2ddcb7ca87a77af579380a6eafd5aff163b44f`).
- **Libro de XV6 (planificación):** <https://mit-pdos.github.io/xv6-riscv-book/sched.html>.
- **OSTEP — *Multi-Level Feedback Queue*:** <https://research.cs.wisc.edu/wind/OSTEP/cpu-sched-mlfq.pdf>.
- **Herramientas:** Google Cloud Shell (Ubuntu 24.04.5 LTS), `gcc-riscv64-linux-gnu` 13.3.0, `qemu-system-riscv64` 8.2.2, `git` 2.43.0 y un asistente de IA empleado como apoyo en diseño de sincronización (`mlfq_lock`), revisión de casos borde, calibración y redacción técnica, con toda la compilación, ejecución y validación realizada directamente en el entorno propio.

---

## 10. Video de sustentación

- **Enlace al video:** `[PENDIENTE: insertar enlace al video antes del commit final]`
