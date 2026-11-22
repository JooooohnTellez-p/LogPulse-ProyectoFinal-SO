# Arquitectura de LogPulse — Avance Fase 1

**Asignatura:** Sistemas Operativos (2026-2) — Universidad Distrital Francisco José de Caldas  
**Integrantes:** John Elkin Téllez Cuatis (`JooooohnTellez-p`), Juan Pablo Porras Ordoñez (`porrasjuanpablo79-prog`), Juan José Santamaría Ortiz (`SantJuz`)

## 1. Diagrama de arquitectura

```text
+-------------------------------------------------------------------------+
| Fase 1 (implementada): procesamiento en modo lote                       |
|                                                                         |
|  loggen --> access_1m.log --> Hilo lector (mmap/read) --> Bufer acotado |
|                                                                |        |
|                                                              pop()      |
|                                                                v        |
|  Salidas (texto/CSV) <-- Fusion (merge) <-- N hilos parseadores (-t N)  |
+-------------------------------------------------------------------------+
                                      |
                                      v
+-------------------------------------------------------------------------+
| Fase 2 (pendiente): multiproceso, modo en vivo e interfaz               |
|                                                                         |
|  Coordinador (fork, waitpid, ncurses, senales)                          |
|      <--> IPC (shm_open, semaforo, pipe) <--> Trabajador (inotify/SHM)  |
+-------------------------------------------------------------------------+
```

## 2. Reparto de tareas por integrante

| Integrante | Fase 1 (avance actual) | Fase 2 (entrega final) |
|---|---|---|
| **John Elkin Téllez Cuatis** (`JooooohnTellez-p`) | `loggen` (`--rotar`), parseador *combined*, métricas Top-10 y exportación CSV | Métricas continuas en vivo, pruebas de rotación y validación de casos límite |
| **Juan Pablo Porras Ordoñez** (`porrasjuanpablo79-prog`) | Búfer acotado (`mutex` + `cond_var`), pool de hilos, píldora venenosa, Valgrind/TSan | Hilo publicador hacia SHM, cierre ordenado ante señales y pruebas de concurrencia |
| **Juan José Santamaría Ortiz** (`SantJuz`) | Lector `mmap()` y `read()`, medición `getrusage()`/`VmRSS`, CLI, `Makefile` y diagrama | Procesos `fork()`/`waitpid()`/`pipe`, `shm_open`, `inotify` (inodo) y panel `ncurses` |
