# PS Vita Hub (`PSVITAHUB`) — v1.4.0

Cliente homebrew moderno de nueva generación para **PlayStation Vita** multi-repositorio (**PSVitaAlive + VitaDB + VitaForge + Libretro + AutoPlugin II**), renderizado de forma nativa a **960×544 / 60 FPS** con aceleración por hardware (**VitaGL**).

**Novedades en 1.4.0.** Catálogo paginado, tarjetas por emulador y género, prioridad para la ficha abierta y mejoras en descargas, instalación y valoraciones. [Consultar todas las mejoras](CHANGELOG.md#v140)

**Reportar un error.** Abre **SELECT → Opciones**, el menú **•••** de una ficha o el aviso de descarga fallida. Añade los pasos que seguiste y confirma. La app envía el diagnóstico y muestra el número de Issue. [Ver los reportes públicos](https://github.com/gt5juanpiquer-star/PSVitaHub/issues)

> **Novedades en `v1.3.0`**:
> - **Reproductor nativo de tráileres en vivo dentro de la ficha (`SceAvPlayer` + `VitaGL`)**: decodificación H.264 por hardware con reproducción embebida en bucle dentro de la tarjeta `Media` (etiqueta **`● EN VIVO`**) y visor a pantalla completa con audio al pulsar `✕`, sin salir de la app y con liberación limpia al volver atrás.
> - **Motor multi-catálogo real (`PSVitaAlive` + `VitaDB` + `VitaForge`)**: descarga directa del snapshot oficial de **VitaForge** (~11.500 títulos con parser SAX de bajo consumo) y **VitaDB** (`rinnegatamante.eu` + respaldo local), incluyendo todos los títulos únicos de las 3 fuentes, deduplicación inteligente (`Title ID` + nombre normalizado), promoción automática de la versión semántica más alta y selector **«Versiones disponibles (X fuentes)»** en el menú **`•••`**.
> - **Almacenamiento y limpieza**: eliminadas todas las referencias textuales a `PS5` en menús y pantallas de almacenamiento.

---

## Novedades en `v1.1.0`

- **Atribución oficial y soporte Multi-Repositorio (`PSVitaAlive` + `VitaDB` + `custom_sources.json`)**: integración nativa de la API oficial de **VitaDB** sin duplicados y etiqueta `Fuente:` / `Catalog source:` en cada ficha.
- **Nueva pestaña `Emuladores` + `ROMs` Homebrew / Dominio Público**: agrupa RetroArch, Adrenaline, DaedalusX64, Flycast, mGBA, Snes9xVITA, PicoDrive, ScummVM y ROMs legales organizadas por sistema (`GBA`, `SNES`, `NES`, `N64`, `PSP`, `PS1`, `Mega Drive`) guardadas automáticamente en `ux0:data/ROMs/<SISTEMA>/` o `ux0:pspemu/`.
- **Lanzador Directo (`Jugar ahora` / `Play Now`)**: abre directamente cualquier juego/port/emulador instalado desde su ficha (y lanza Adrenaline para ISOs/PBP de PSP/PS1).
- **Gestor Completo de Plugins taiHEN + Copias de Seguridad**: pestañas `taiHEN` y `Backups` en Utilidades para activar/desactivar (`#`) o quitar plugins de `config.txt` y crear/restaurar copias `ux0:data/PSVitaHub/backups/config_YYYYMMDD_HHMMSS.txt` con 1 toque.
- **Tráiler Oficial de YouTube en cada ficha**: búsqueda y caché asíncrona (`trailers_cache.json`) con tarjeta **▶ Tráiler Oficial** (`△`) que abre YouTube directamente.
- **Sistema Global de Estrellas (1–5) y Comentarios Multi-Idioma**: conectado de serie a **Cloudflare Workers + D1**, con identificador anónimo `SHA-256` (`sceKernelGetOpenPsId`), apodo editable, filtro de idioma y teclado nativo `sceImeDialog`.
- **Notificaciones nativas `SceLsdb` + Acelerador 4× para `archive.org` + Detector de reinicio automático**: icono real del juego en `bgdl`, lanzamiento directo al tocar la notificación completada, BearSSL `-O3` con `ChaCha20-Poly1305` y 4 conexiones `Range` paralelas para `archive.org`.

---

## Créditos, Fuentes y Licencias / Credits, Sources & Licenses

**PS Vita Hub** integra y agradece explícitamente el trabajo de los siguientes proyectos comunitarios:

- **VegettoSan (`PSVitaAlive`)**: [https://github.com/VegettoSan/PSVitaAlive](https://github.com/VegettoSan/PSVitaAlive) — Catálogos base utilizados bajo su licencia oficial [`CATALOG_LICENSE.md`](https://github.com/VegettoSan/PSVitaAlive/blob/main/CATALOG_LICENSE.md).
- **Rinnegatamante & VitaDB (`VitaDB API`)**: [https://vitadb.rinnegatamante.it/](https://vitadb.rinnegatamante.it/) — API oficial de homebrews, ports y emuladores.
- **josephinoo (`VitaForge`)**: [https://github.com/josephinoo/vitaForge](https://github.com/josephinoo/vitaForge) — Fuente comunitaria adicional de ports, Data Files y catálogo compatible.
- **Team ONElua (`AutoPlugin II`)**: [https://github.com/ONElua/AutoPlugin2](https://github.com/ONElua/AutoPlugin2) — Referencia e inspiración del gestor de plugins taiHEN.
- **Libretro Team (`RetroArch / Cores`)**: [https://www.libretro.com/](https://www.libretro.com/) — Ecosistema de emulación y colecciones homebrew/dominio público.

## Política de Versionado Semántico (`X.Y.Z`)

- **Actualizaciones grandes / nuevas funcionalidades (`X.Y.0`)**: incrementa el segundo dígito y reinicia el tercero a `0` (ej. `1.0.0` → `1.1.0`).
- **Correcciones rápidas / mejoras menores (`X.Y.Z`)**: incrementa el tercer dígito (ej. `1.1.0` → `1.1.1`).

---

## Características principales

- **Interfaz PS5 Store nativa a 60 FPS sin bloqueos (sin logo de VitaGL)**:
  - Pantalla de arranque propia a resolución nativa `960×544` (`app0:assets/splash_psvitahub.png`) desde el primer frame.
  - Navegación 100% con botones (buffer completo de 16 paquetes del mando + filtros y ordenación por cruceta) y **controlador táctil multi-dirección a 60 FPS** (`sceTouchPeek`, bloqueo de eje, arrastre 1:1, inercia cinética y *rubber-banding*).
  - Cabeceras fijas con `glScissor` anidado estricto, pestañas **Últimos**, **Colecciones**, **Ports**, **Utilidades** y **Explorar** (con tarjetas de **Plataformas** y **Géneros**) y **selector de ordenación** (*Recientes / A–Z / Mayor tamaño / Menor tamaño / Instalados*).
  - **Game Hub a pantalla completa**: galería dinámica *Ken Burns*, **detector de plugins requeridos** (`kubridge`, `fd_fix`, `rePatch`, etc.) con instalación en 1 clic, **comprobación previa de espacio libre en `ux0:`**, **desinstalación completa asíncrona** (burbuja LiveArea + parches + licencias + *Data Files*) y favoritos persistentes.
  - **Audio ambiental estéreo a 44100 Hz** (`-3 dBFS`) y detección automática de idioma (**Español / English**).
- **Descargas nativas en segundo plano + extracción 64 bits ZIP64 (>2 GB)**:
  - Daemon residente ultraligero en C puro dentro de `SceShell` (`psvitahub_daemon.suprx`) con **BearSSL 0.6 TLS 1.2** embebido, proxy `HTTP/1.1 Range` (`127.0.0.1:19850`) y extracción nativa de 64 bits (`SceIofilemgr` `unzOpen2_64`) para ports grandes (>2 GB / >4 GB) sin errores `C2`.
- **Caché persistente de portadas + Catálogos JSON personalizados (`custom_sources.json`)**:
  - Arranque instantáneo desde disco (`index.bin` sin bloqueos, hilos aislados en CPU 1/2 que ceden paso al navegar), soporte para fuentes JSON personalizadas en `ux0:data/PSVitaHub/custom_sources.json` y auto-actualización directa desde GitHub Releases (`SelfUpdater`).

---

## Controles

| Control | Acción |
|---|---|
| `D-Pad` / `Stick Izquierdo` | Navegar carruseles, cuadrícula y botones |
| `Pantalla táctil` | Arrastrar 1:1 horizontal/vertical con inercia, tocar tarjetas y botones |
| `✕` | Abrir Game Hub / Confirmar / Descargar / Desinstalar |
| `○` | Volver atrás / Cerrar modal o panel lateral |
| `△` | Búsqueda (teclado nativo `sceImeDialog`) |
| `□` | Abrir / cerrar panel lateral de Descargas |
| `L1` / `R1` | Cambiar pestaña superior / Pasar capturas en Game Hub |
| `START` | Menú de sincronización (novedades / forzar todas las portadas) |
| `SELECT` | Opciones (Música, Idioma, Sincronizar, Plugins, Actualizaciones) |

---

## Compilación desde código fuente (VitaSDK)

1. Instala las dependencias en VitaSDK:

```bash
vdpm curl openssl zstd zlib
```

2. Descarga los plugins empaquetables oficiales:

```bash
./scripts/fetch_plugins.sh
```

3. Compila el daemon y el `.vpk`:

```bash
mkdir -p build && cd build
cmake ..
cmake --build . -j4
```

Al finalizar se generarán:
- `build/src/daemon/psvitahub_daemon.suprx`
- `build/PSVitaHub.self`
- `build/PSVitaHub.vpk` (Title ID: `PSVITAHUB`)

---

## Apoya el proyecto

Si **PS Vita Hub** te resulta útil y quieres apoyar su desarrollo y mantenimiento continuo:

[![Donar con PayPal](https://img.shields.io/badge/Donar-PayPal-0070BA?style=for-the-badge&logo=paypal&logoColor=white)](https://www.paypal.me/Juanpimou)

👉 **[https://www.paypal.me/Juanpimou](https://www.paypal.me/Juanpimou)**

---

## Aviso Legal / Legal Disclaimer

### Español
- **PS Vita Hub** es un proyecto de software libre, gratuito y sin ánimo de lucro, sin relación, patrocinio ni afiliación alguna con **Sony Interactive Entertainment Inc.** ni con sus marcas registradas (*PlayStation*, *PlayStation Vita*, *PS5*).
- Esta aplicación **no aloja, almacena ni distribuye** juegos comerciales, ROMs, copias protegidas por derechos de autor ni archivos binarios propietarios; actúa únicamente como cliente lector de índices externos configurables y fuentes comunitarias públicas de software homebrew de código abierto (como VitaDB).
- Todos los enlaces y metadatos mostrados proceden dinámicamente de servidores de terceros independientes. Los desarrolladores de PS Vita Hub no tienen control sobre dichos servidores ni se responsabilizan del contenido alojado en ellos ni del uso que cada usuario haga de la aplicación. El usuario es el único responsable de asegurarse de poseer las licencias o copias legítimas originales de cualquier software cuyos archivos complementarios utilice.

### English
- **PS Vita Hub** is a free, non-profit, open-source project with no affiliation, endorsement, or association with **Sony Interactive Entertainment Inc.** or its registered trademarks (*PlayStation*, *PlayStation Vita*, *PS5*).
- This application **does not host, store, or distribute** commercial games, ROMs, copyrighted material, or proprietary binary files; it operates strictly as a client browser for configurable external indexes and open-source community homebrew sources (such as VitaDB).
- All displayed links and metadata are dynamically retrieved from independent third-party servers. The developers of PS Vita Hub have no control over those servers and assume no responsibility for third-party hosted content or for how the application is used. Users are solely responsible for ensuring they own legitimate original copies or licenses for any software whose companion data files they use.
