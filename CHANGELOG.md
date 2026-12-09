# Changelog — PS Vita Hub

## v1.4.0

### Reportar un error desde la Vita

Desde **SELECT → Opciones**, desde el menú **•••** de una ficha o desde un aviso de descarga fallida, elige **Reportar un error**. Añade los pasos que seguiste y confirma el envío. El reporte se publica en los Issues de GitHub e incluye un diagnóstico descargable en TXT con la versión, el título, la fase y el código de error cuando están disponibles. La app muestra el número de Issue cuando GitHub confirma la publicación. El reporte no adjunta partidas guardadas, el registro completo ni enlaces de descarga. [Ver los reportes públicos](https://github.com/gt5juanpiquer-star/PSVitaHub/issues)

### Catálogo y navegación

- El catálogo y el buscador muestran el total de resultados. La navegación por páginas permite llegar a cualquier título, incluso después de los primeros 300.
- Los filtros de fuente se combinan con los de plataforma, género y emulador. El orden se aplica a todos los resultados filtrados.
- **Emuladores** ofrece tarjetas por sistema. Cada tarjeta muestra las ROM disponibles para ese emulador y permite descargarlas.
- **Ports** y **Explorar** muestran las 16 tarjetas de género en una fila horizontal desplazable. En Explorar se pueden combinar género y plataforma.

### Fichas y valoraciones

- Al abrir una ficha, la app prioriza su portada, sus capturas y sus consultas de tráiler y valoraciones. La carga de portadas ajenas y la sincronización del catálogo se retoman al salir. Las descargas de juegos y datos siguen en LiveArea.
- Al cambiar de ficha, se cancelan las consultas anteriores. Cambiar de idioma limpia el estado de carga anterior y el mismo filtro se aplica en la ficha y en el diálogo de valoraciones.
- Las portadas dañadas se vuelven a descargar y solo se guardan en la caché cuando se han escrito por completo. La app conserva el catálogo local si falla su reemplazo.
- El tráiler empieza al pulsar **Ver tráiler**. La lectura de reseñas desde la tarjeta se hace en segundo plano.
- La app evita envíos duplicados de valoraciones. El servidor guarda el voto y el comentario juntos para evitar resultados parciales. Los límites de texto respetan tildes y emojis.

### Descargas e instalación

- **Descargar** cambia de inmediato a **En cola**. La preparación se hace en segundo plano y los toques repetidos no duplican la tarea.
- Las descargas nativas siguen apareciendo en el gestor de LiveArea. Cuando se cancela una allí, también desaparece de la cola de la app.
- La reanudación valida los bloques recibidos y conserva el progreso válido cuando la fuente permite continuar. Los registros de cola conservan una copia de respaldo durante el reemplazo.
- Mejoras de compatibilidad con ZIP64, paquetes grandes y archivos de datos. El instalador comprueba los archivos extraídos y recupera los originales si falla un reemplazo.
- Se verifica la instalación y desinstalación antes de mostrar el resultado. Las actualizaciones de juegos VPK tienen su propio aviso. En PKG nativos, el aviso se muestra al detectar el cambio de la versión instalada.
- El catálogo, las portadas, los tráileres, las reseñas y las descargas gestionadas por la app validan los certificados HTTPS. El actualizador de PSVitaHub comprueba la huella SHA-256 cuando GitHub la proporciona.

Esta versión incluye el módulo de descargas **132**. Tras instalar el VPK, abre PSVitaHub y reinicia la consola si la app te lo indica.

## v1.3.5
- **⚠️ Importante: Es necesario reiniciar la PS Vita tras actualizar** para aplicar las mejoras del motor de descargas en segundo plano.
- Eliminado el límite de 300 títulos: ahora se muestra el catálogo completo fusionado con navegación fluida.
- Corrección de errores `C2` en descargas desde GitHub Releases, enlaces indirectos y actualizaciones de juegos ya instalados.
- Nueva opción **Reportar error** en 1 toque desde la ficha de cada juego y en los avisos de descarga.

## v1.3.4
- Arranque más fluido y estable sin saltos de portadas ni cambios bruscos de catálogo.
- Nuevas animaciones suaves al abrir y cerrar los visores de vídeo, imágenes y comentarios.
- Tráileres más rápidos con precarga en la ficha y reproducción más estable.
- Corrección en el teclado del buscador y mayor estabilidad en las descargas en segundo plano.

## v1.3.3
- Reproducción fluida en streaming de los tráileres desde el visor integrado.
- Corrección en el acceso a Favoritos y en el aviso de reinicio de plugins.
- Mejoras en la compatibilidad de descargas combinadas (VPK + Datos) y herramientas de diagnóstico de catálogos.
- Añadido Aviso Legal y condiciones de uso en la aplicación y documentación.

## v1.3.2
- Mejoras de estabilidad en las descargas y limpieza automática de notificaciones tras instalar datos.

## v1.3.1
- Visor integrado en ventana emergente para los tráileres sin salir de la aplicación.

## v1.3.0
- Fusión completa de catálogos mostrando siempre la versión más reciente por defecto.
- Reproducción integrada de tráileres en la ficha del juego.

## v1.2.0
- Nuevo apartado de Almacenamiento y limpieza de archivos temporales.
- Soporte multi-catálogo con selector de versiones disponibles.
- Mejoras visuales en los iconos de la ficha.

## v1.1.1
- Rediseño de la ficha del juego con secciones verticales y estrellas vectoriales.
- Nueva sección de Agradecimientos en el menú `SELECT`.

## v1.1.0
- Nuevo diseño de ficha con carátula, galería multimedia, valoraciones y comentarios de la comunidad.
- Nueva sección de Emuladores y ROMs, lanzador directo de juegos instalados y gestor de plugins con copias de seguridad.
- Añadida sección de Agradecimientos en el menú `SELECT`.

## v1.0.0
- Lanzamiento inicial de PS Vita Hub.
- Catálogo unificado de homebrew, ports y utilidades con descargas en segundo plano.
