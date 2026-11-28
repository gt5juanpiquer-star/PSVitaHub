# PS Vita Hub (`PSVITAHUB`) — v0.9.5

Cliente homebrew moderno de nueva generación para **PlayStation Vita** basado en los catálogos de **PSVitaAlive**, renderizado de forma nativa a **960×544 / 60 FPS** con aceleración por hardware (**VitaGL**).

---

## Características principales

- **Interfaz PS5 Store nativa a 60 FPS (sin logo de VitaGL)**:
  - Pantalla de arranque propia a resolución nativa `960×544` (`app0:assets/splash_psvitahub.png`) desde el primer frame.
  - Navegación completa con botones y **controlador táctil multi-dirección a 60 FPS** (`sceTouchPeek` de alta frecuencia, bloqueo de eje horizontal/vertical, arrastre 1:1, inercia cinética y *rubber-banding* elástico).
  - Cabeceras fijas con `glScissor` anidado estricto (cero solapamientos al hacer scroll), pestañas **Últimos**, **Colecciones**, **Ports**, **Utilidades** y **Explorar** (con tarjetas visuales de **Plataformas** y **Géneros**).
  - **Game Hub a pantalla completa**: galería dinámica con efecto *Ken Burns* y *crossfade*, instalación/actualización en 1 clic, **desinstalación completa asíncrona** (burbuja LiveArea + parches + licencias + *Data Files* en `ux0:data/`), menú contextual `•••` y favoritos persistentes.
  - **Audio ambiental estéreo a 44100 Hz** (`-3 dBFS`) y detección automática de idioma del sistema (**Español / English**).
- **Descargas nativas en segundo plano incluso al cerrar la app (`psvitahub_daemon.suprx`)**:
  - Daemon residente ultraligero en C puro dentro de `SceShell` (`*main`) con **BearSSL 0.6 TLS 1.2** embebido (ECDSA + RSA + ChaCha20-Poly1305 + AES-GCM + SNI) y proxy `HTTP/1.1 Range` local (`127.0.0.1:19850`).
  - Todas las categorías (`PS Vita`, `Ports` + `Data Files`, `Homebrew`, `PSP`, `PS1`, `Utilidades`) pasan por la bandeja nativa oficial de notificaciones de PS Vita (`ux0:bgdl/t/`), continúan al cerrar la aplicación y se instalan/descomprimen automáticamente al llegar al 100%.
- **Caché masiva persistente de portadas + sincronización diferencial**:
  - Arranque instantáneo desde disco (`ux0:data/PSVitaHub/catalogs/` y `ux0:data/PSVitaHub/cache/` con índice binario rápido `index.bin`).
  - Descarga automática en segundo plano de todas las portadas faltantes (incluyendo portadas de **PS1**) con notificación flotante de progreso, más menú **`START`** (*Sincronizar novedades* / *Forzar actualización de todas las portadas*).
- **Auto-actualización integrada (`SelfUpdater`)**:
  - Comprueba automáticamente nuevas *Releases* `.vpk` en GitHub y permite actualizar **PS Vita Hub** directamente desde la consola.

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
