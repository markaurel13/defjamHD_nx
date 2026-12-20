# Def Jam: Fight for NY — Nintendo Switch Port (`defjamHD_nx`)

Port nativo para Nintendo Switch de **Def Jam: Fight for NY (Original Xbox, 2004, NTSC-U, Title ID `0x45410049`)** mediante recompilación estática a C/ARM64.

## Arquitectura
- **Renderer**: Deko3D bare-metal (`xboxrecomp/src/nv2a_dk/nv2a_dk.c`) con `uam` parcheado vendored (`thirdparty/uam/`) y caché persistente de shaders en SD (`sdmc:/switch/defjamx/dksh_cache.bin`).
- **Audio**: `libnx audout` directo.
- **Input**: `libnx` (`xboxrecomp/src/input/xinput_nx.c`).
- **Texturas HD**: Soporte `XRTEX01` (`nv2a_hdtex.c`, carga desde `sdmc:/switch/defjamx/mods`).
- **Overlay de FPS**: Activación/desactivación en consola con `L + R + D-Pad Down`.

## Requisitos para compilar
- `devkitPro` con `devkitA64`, `libnx` y `deko3d`.
- `cmake`, `ninja` y herramientas estándar de compilación en Linux.

## Compilación (Switch / Deko3D)
```bash
# Desde la raíz del repositorio
./switch/build_dk.sh
```
O manualmente si ya existe `build-switch-dk/`:
```bash
cmake --build build-switch-dk -- -j$(nproc)
```
El ejecutable se genera en `build-switch-dk/defjam_recomp.nro` y debe copiarse a la microSD como:
```text
sdmc:/switch/defjamx/defjamx.nro
```

## Archivos NO incluidos en el repositorio
Por tamaño, copyright o seguridad, **no** se suben a GitHub:
- Archivos originales del juego (`game/`, `Def Jam - Fight for NY (USA)/`, `*.iso`, `*.xiso`, `*.xbe`).
- Layout de la tarjeta SD (`switch_sd/`).
- Builds (`build-*/`), entornos virtuales (`.venv/`), logs (`*.log`, `defjamx_log.txt`) y salida de desensamblado (`xboxrecomp/tools/disasm/output/`).
- Credenciales locales (`github_credentials`).

## Notas de desarrollo
- **NO ejecutar `tools/regen.sh`** sin respaldo previo: `gen/` incluye correcciones manuales de funciones divididas y stubs en `gen/recomp_stubs_unresolved.c`.
- Ver [AGENTS.md](AGENTS.md) para las reglas de diagnóstico, medición y compilación en hardware real.
