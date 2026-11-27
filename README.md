# LogPulse

Proyecto final de **Sistemas Operativos (2026-2)** — Tecnología en Sistematización de Datos (Universidad Distrital Francisco José de Caldas).

LogPulse es un analizador de logs de servidor web (formato combinado de Apache o Nginx con el tiempo de respuesta al final) hecho en C++17 para consola de Linux. Funciona en dos modos: para archivos grandes ya guardados (**lote**) y para seguir un log mientras va creciendo (**en vivo**, tipo `tail -f`), mostrando las métricas en un panel de `ncurses`.

## Integrantes

- **John Elkin Téllez Cuatis** (`JooooohnTellez-p`)
- **Juan Pablo Porras Ordoñez** (`porrasjuanpablo79-prog`)
- **Juan José Santamaría Ortiz** (`SantJuz`)

## Qué necesita para compilar

En Ubuntu / Debian hay que tener el compilador, `make`, los encabezados de `ncurses` y (si van a correr las pruebas) `valgrind`:

```bash
sudo apt-get update
sudo apt-get install -y build-essential libncurses-dev valgrind
```

## Cómo compilar y usarlo rápido

```bash
# 1. Compilar todo (logpulse y el generador loggen)
make clean && make

# 2. Generar un archivo de prueba de 1 millón de líneas (queda en data/access_1m.log)
make gen

# 3. Correr el análisis en modo lote (abre el panel ncurses)
make run
```

También se puede correr directo indicando cuántos hilos usar (`-t`, entre 1 y 16) o varios archivos al tiempo:

```bash
./logpulse -m lote -t 4 data/access_1m.log
./logpulse -m lote -t 4 archivo1.log archivo2.log
```

Para comparar `mmap()` contra `read()` y sacar de una vez el CSV:

```bash
make compare
```

## Cómo probar el modo en vivo (en dos terminales)

En la **terminal 1** se arranca el monitor sobre el archivo que se va a vigilar:

```bash
./logpulse -m vivo -t 4 data/en_vivo.log
```

En la **terminal 2** se ponen a escribir líneas y a rotar el archivo con `loggen`:

```bash
./loggen -o data/en_vivo.log -n 0 -r 50 --rotar 500
```

Dentro del panel `ncurses` funcionan estas teclas:
- `p`: pausar o reanudar la vista en pantalla
- `e`: exportar las métricas actuales a un archivo CSV
- `q` (o `Ctrl+C`): cerrar limpio, recogiendo procesos y borrando la memoria compartida

## Otras opciones y extras que agregamos

- **Bloqueo de instancia única (`flock`)**: por defecto no deja abrir dos `logpulse` al tiempo sobre el mismo archivo de bloqueo (`/tmp/logpulse.lock`). Si de verdad se quiere abrir otro aparte, se pasa `--no-lock` o `--lock-file otra_ruta.lock`.
- **Leer archivos comprimidos `.gz`**: si se pasa un archivo terminado en `.gz`, lanza `zcat` como proceso hijo (`fork` + `dup2` + `exec`) y lo lee sin descomprimirlo en disco:
  ```bash
  ./logpulse -m lote -t 4 data/access.log.gz
  ```
- **Relanzamiento automático (`--relanzar`)**: en modo en vivo, si un proceso trabajador muere (por ejemplo con `kill -9`), el coordinador lo vuelve a levantar desde el último desplazamiento guardado en memoria compartida:
  ```bash
  ./logpulse -m vivo -t 4 --relanzar data/en_vivo.log
  ```

## Pruebas y mediciones

```bash
# Correr toda la batería de pruebas (1M líneas, Valgrind, ThreadSanitizer, rotación, kill -9, PTY ncurses y extras)
./scripts/verify_advance.sh

# Correr las mediciones de rendimiento (mmap vs read y 1, 2, 4, 8 hilos)
make bench
```

## Limitaciones que quedaron

- Cuando se analizan varios archivos al mismo tiempo, cada trabajador guarda en memoria compartida su propio Top 10 (IPs, URLs y URLs lentas) y el coordinador los junta; si una IP aparece de #11 en cada archivo por separado, no alcanza a entrar en ese resumen fijo de SHM.
- Si se corre el modo en vivo desde WSL2 apuntando a carpetas de Windows (`/mnt/c/...`) mientras escribe un programa de Windows, `inotify` puede no avisar igual que en un disco nativo de Linux (`ext4`). Dentro de Ubuntu o escribiendo desde Linux sí funciona normal.
- En modo lote con varios hilos sobre un archivo ya cacheado en RAM, `mmap()` y `read()` dan tiempos muy parecidos porque el cuello pasa a ser la caché de memoria y el hilo lector a partir de 4–8 hilos.
