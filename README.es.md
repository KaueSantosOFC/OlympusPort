# OlympusPort

[English](README.md) · [Português (Brasil)](README.pt-BR.md) · **Español**

[![ko-fi](https://ko-fi.com/img/githubbutton_sm.svg)](https://ko-fi.com/U7K62C1YBT)
[![GitHub Sponsors](https://img.shields.io/badge/GitHub_Sponsors-apoya-ea4aaa?logo=githubsponsors&logoColor=white)](https://github.com/sponsors/KaueSantosOFC)

**God of War III Remastered** (PS4) recompilado estáticamente para **Nintendo Switch**.

El código x86-64 del juego se traduce a C y se compila para la CPU ARM de la Switch, un runtime nativo reemplaza las
bibliotecas del sistema de la PS4, y los comandos de GPU y los shaders del juego se traducen a la GPU de la Switch
([deko3d](https://github.com/devkitPro/deko3d)). No es un emulador: el juego corre como un programa nativo de Switch.

> **No se incluye ningún archivo del juego**, ni nada derivado de él (código traducido, imagen del ejecutable, cachés
> de shaders). Todo se genera en tu computadora a partir de **tu propio** dump de PS4 (CUSA01623, actualización 01.02).
> Este proyecto no está afiliado a Sony Interactive Entertainment ni a Santa Monica Studio.
> God of War es una marca de Sony Interactive Entertainment.

## Estado

Jugable, todavía en desarrollo. Problemas conocidos:

- Sin la caché de shaders precompilada, los efectos tironean la primera vez que aparecen (ver [Shaders](#shaders)).
- Las escenas pesadas (muchos efectos, la vista de Hades) bajan a unos 20 FPS; la mayor parte del juego mantiene 30.
- La cámara de la pelea con Poseidón a veces se aleja.
- La música a veces se superpone al final de una pelea; chasquidos de audio ocasionales.

La lista completa (en portugués) está en [docs/switch/PENDENCIAS.md](docs/switch/PENDENCIAS.md).

## Qué necesitas

- Una Switch con firmware personalizado ([Atmosphère](https://github.com/Atmosphere-NX/Atmosphere)) y
  [Sphaira](https://github.com/ITotalJustice/sphaira), para crear el forwarder.
- Tu dump de God of War III Remastered: **CUSA01623, actualización 01.02**, descifrado (ver [El dump](#el-dump)).
- Una PC con Windows, Linux o macOS, y:
  - [Python 3](https://www.python.org/downloads/) (en Windows, marca "Add python.exe to PATH" en el instalador);
  - [Docker Desktop](https://www.docker.com/products/docker-desktop/) o [Podman](https://podman.io) (en Linux, el
    paquete `podman` o `docker`).
  - Unos 8 GB libres para la compilación y unos 24 GB para el juego preparado para la tarjeta SD (`out/jogo_sd`);
    en la tarjeta ocupa los mismos 24 GB.

Todo lo demás (devkitPro, compiladores, paquetes de Python) viene dentro del contenedor de compilación, que se
prepara la primera vez.

## El dump

El generador espera la carpeta del juego tal como la extraen las herramientas de dump de PS4:

```
CUSA01623/
├── eboot.bin        el ejecutable, descifrado
├── sce_module/      libc.prx, libSceFios2.prx
├── sce_sys/         param.sfo (título CUSA01623, versión 01.02)
├── EXEC/            WAD, CINEMATICS, SOUNDS... (los datos del juego)
└── ENGLISH/  FRENCH/  PORTUGUESE/  SPANISH/
```

- **Con la actualización aplicada** (una sola carpeta, versión 01.02) o **con el juego base y la actualización en
  carpetas separadas**: ambas funcionan. Una carpeta de actualización al lado del juego (por ejemplo `CUSA01623-app` y
  `CUSA01623-patch`) se encuentra sola.
- **Los archivos `.pkg`** hay que extraerlos antes. **Un `eboot.bin` cifrado** se rechaza: el dump debe estar
  descifrado.
- El generador lee la carpeta y muestra lo que encontró (título, versión, actualización, `eboot.bin`, cantidad de
  WAD) antes de generar nada. Solo CUSA01623 se probó en la Switch.

## Generar el paquete

### Con la ventana (Windows, Linux, macOS)

1. Descarga este repositorio (**Code → Download ZIP** y extráelo; o `git clone`).
2. Abre Docker Desktop (o Podman Desktop).
3. Abre el generador:
   - **Windows:** doble clic en `gerar.bat`.
   - **Linux / macOS:** `./gerar.sh` (o `python3 gerar.py`). En Linux la ventana necesita tkinter:
     `sudo dnf install python3-tkinter` (Fedora) o `sudo apt install python3-tk` (Debian, Ubuntu).
4. Elige la carpeta de tu dump. El panel de verificación muestra lo que encontró; corrige lo marcado con ✗.
5. Opcionalmente elige el `recipes-hash2-aes.bin` de GOW3rehooked (ver [Shaders](#shaders)).
6. Haz clic en **Generar paquete**. La primera vez tarda de 10 a 20 minutos (se descarga y prepara la imagen de
   compilación); las siguientes, unos 5 minutos. El paquete queda en `out/pacote`. Con **Preparar el juego para la
   tarjeta SD** marcado (por defecto), el juego listo para la tarjeta queda en `out/jogo_sd`: unos 10 a 20 minutos
   más la primera vez (se comprimen los WAD), y solo lo que cambió en las siguientes.

### Desde la línea de comandos

```sh
./gerar.sh /ruta/a/CUSA01623                     # Linux / macOS
gerar.bat C:\dumps\CUSA01623                     # Windows
./gerar.sh /ruta/a/CUSA01623 --atualizacao /ruta/a/CUSA01623-patch   # actualización separada
./gerar.sh --de nro                              # rehace solo el NRO y el paquete
./gerar.sh /ruta/a/CUSA01623 --jogo-em /ruta/a/la/tarjeta   # el juego directo en la tarjeta SD
./gerar.sh /ruta/a/CUSA01623 --com-bonus         # con los vídeos extra (16 GB más)
./gerar.sh /ruta/a/CUSA01623 --sem-jogo          # solo el paquete; el dump lo copias tú
```

`python3 gerar.py --help` y `./gerar.sh --help` listan todas las opciones. Los pasos, en orden (`scripts/pacote.py`;
sus nombres para `--de`/`--ate` son `imagem`, `codigo`, `uam`, `gpulib`, `nro`, `pacote`, `jogo`):

1. **imagen:** `scripts/prepare.py` y `scripts/link_modules.py` enlazan el ejecutable con los módulos que trae el
   juego (`out/boot-linked.bin`).
2. **código:** `scripts/recompile_all.py` traduce el juego a C en `switch/source/game/`, y las pasadas lo optimizan:
   `direct_calls`, `game_hooks`, `frame_stages`, `abi_calls`, `live_calls`, `shuffles`, `spin_local`, `inline_leaves`,
   `pshufb_tbl`, `perm_neon`, `ret_rip`, `import_calls`.
3. **UAM**, **gpulib** y **NRO:** el compilador de shaders de la consola, la biblioteca de traducción de shaders y el
   NRO.
4. **paquete:** `out/pacote`, lo que va en la tarjeta SD, con LEAME.txt.
5. **juego:** `out/jogo_sd`, el dump listo para la tarjeta: base y actualización juntas, sin los vídeos extra (los
   vídeos detrás de cámaras del menú principal) y con los WAD comprimidos con LZ4 (`tools/wadz/wadz_pack.c`, en el
   formato que lee `switch/source/wadz.c`; cada WAD se comprueba después de comprimirlo). 23 GB de WAD quedan en
   unos 15 GB, y la consola lee los dos tipos.

El dump y el código generado se comparan con la compilación probada (`scripts/referencia.json`): con el mismo dump,
el código sale idéntico al que se probó. En Windows y macOS la compilación corre dentro de un volumen del contenedor
(allí, una carpeta compartida con el contenedor es lenta) y solo el paquete vuelve a la carpeta; el juego se graba
directamente en `out/jogo_sd`.

## Instalar en la Switch

1. Copia la carpeta `switch` de `out/pacote` a la raíz de la tarjeta SD.
2. Copia la carpeta `switch` de `out/jogo_sd` a la raíz de la tarjeta SD: es el juego (unos 24 GB). Sin los vídeos
   extra, elegir uno muestra un aviso y el juego sigue en el menú. Generado con `--sem-jogo`: copia tu dump a
   `sdmc:/switch/gow3/game/CUSA01623/` (base y actualización separadas: copia la base y luego la actualización
   encima); el juego lee los WAD comprimidos y los originales.
3. En Sphaira, crea un forwarder de `sdmc:/switch/gow3/gow3_switch.nro` con **espacio de direcciones de 39 bits** y
   **4 núcleos**, y abre el juego siempre desde él.

En el juego, **+** y **−** juntos abren el menú de opciones (resolución, FPS, relojes, overlay, cinemáticas,
diagnóstico).
Solos, **+** es el botón Options del mando (el menú de mejoras) y **−** el clic del panel táctil (el menú de pausa:
opciones del juego, modo foto, reiniciar desde el checkpoint, salir).

### Pantalla inicial, relojes e idioma

La pantalla inicial espera 30 segundos antes de abrir el juego. **[A]** juega al momento, **[Y]** precompila los
shaders, **[X]** cambia el idioma y **[−]** cambia el modo de reloj; estos dos detienen la cuenta.

- **Modo de reloj** (también en la pestaña Reloj del menú, y se aplica al momento):
  - **Predeterminado del proyecto** (recomendado): el juego usa CPU 1785, GPU 768 y memoria 1600 MHz mientras corre.
  - **Manual**: el juego no toca los relojes, y valen los de Horizon OC, sys-clk o la consola. Elígelo para usar tu
    propio perfil de overclock.
- **Idioma**: Português, English, Español o automático (el idioma de la consola). Se aplica a la pantalla inicial y al
  menú de opciones; el texto del juego sigue el idioma de las Opciones del propio juego.

### Shaders

En el primer inicio, **[Y]** en la pantalla inicial precompila la caché de shaders de todo el juego en la consola
(cerca de una hora). Usa las recetas de [GOW3rehooked](https://github.com/cuesta4/GOW3rehooked)
(`recipes-hash2-aes.bin`, GPL v2 o posterior): descarga el archivo de allí y elígelo en la ventana (o
`--receitas <archivo>`), o cópialo a `sdmc:/switch/gow3/`. Sin la caché, los shaders se compilan mientras juegas.
Cuando una actualización cambia el traductor de shaders (las notas de la versión lo avisan), haz el [Y] de nuevo:
reutiliza los módulos que no cambiaron y tarda menos.

**No compartas el paquete:** está hecho con tu copia del juego.

## Problemas comunes

| Mensaje | Qué hacer |
|---|---|
| Docker / Podman no respondió | Abre Docker Desktop o Podman Desktop y espera a que inicie. |
| Archivos `.pkg` / no se encontró el juego | Extrae el juego y elige la carpeta con `eboot.bin`. |
| `eboot.bin` cifrado | El dump debe estar descifrado (eboot y módulos en claro). |
| Falta la actualización | Aplica la actualización 01.02, o elige su carpeta en "Actualización". |
| Un paso falló | El log completo está en `out/gerar.log`. Abre un issue con él (no contiene datos del juego). |

## Estructura del repositorio

| Carpeta | Contenido |
|---|---|
| `gerar.py`, `gerar.sh`, `gerar.bat` | El generador (ventana y línea de comandos) |
| `scripts/` | Preparación del dump, generación del código y sus pasadas, `pacote.py` (los pasos de compilación) |
| `tools/x64recomp` | El recompilador estático x86-64 → C |
| `switch/source` | El runtime de la Switch: bibliotecas de PS4, hilos, memoria, comandos de GPU, audio, menús |
| `switch/gpulib` | Traducción de shaders y el renderizador deko3d |
| `src/` | Partes del runtime del port de PC usadas en la Switch |
| `gpu/` | shadPS4 incluido (recompilador de shaders y definiciones de la GPU) |
| `tools/aot`, `tools/recipes` | Precarga de shaders (PC y consola) |
| `tools/` | Herramientas de prueba y medición en la consola ([sys-botbase](https://github.com/masagrator/sys-botbase)), perfiles |
| `third_party/` | Dependencias incluidas |
| `docs/switch` | Diario de desarrollo, plan y pendientes (en portugués) |

Las herramientas que hablan con la consola leen su IP de `SWBOT_IP` o de `tools/console_ip.txt` (archivo local, fuera
de git). Si cambias una pasada, prueba la compilación y graba la nueva referencia con `./gerar.sh --gravar-referencia`.

## Apoya el proyecto

Si el port te ayudó y quieres apoyar su desarrollo: [Ko-fi](https://ko-fi.com/U7K62C1YBT) o
[GitHub Sponsors](https://github.com/sponsors/KaueSantosOFC).

## Créditos y licencia

Este proyecto nació del port de PC de God of War III Remastered de Felipe Prado
([SpartanPort](https://github.com/FelipePrado0/SpartanPort)), que viene de
[bloodborne_pc](https://github.com/deadinside28/bloodborne_pc) de deadinside28 y del port para Windows de
[Supermedo](https://github.com/Supermedo/bloodborne_pc). El catálogo de variantes de shaders, las recetas y varias
correcciones del juego vienen de [GOW3rehooked](https://github.com/cuesta4/GOW3rehooked) de cuesta4. La lista
completa de créditos y licencias de terceros está en [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

GNU GPL v2 o posterior ([LICENSE](LICENSE)). Los componentes de terceros mantienen sus propias licencias.
