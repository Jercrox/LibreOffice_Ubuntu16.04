# LibreOffice 26.8.4 para Ubuntu 16.04 (GLIBC 2.23)

Paquete `.deb` único (`amd64`) de **LibreOffice 26.8.4** (`26.8.4.1`, interfaz en inglés y español + diccionario español) adaptado para funcionar en **Ubuntu 16.04 LTS (Xenial Xerus)** (`ldd (Ubuntu GLIBC 2.23-0ubuntu11.3) 2.23`, `GTK 3.18.9`).

> Requisito de procesador: arquitectura `x86-64-v2` (procesadores Intel/AMD de 64 bits modernos desde ~2009 en adelante con instrucciones SSE4.2/POPCNT).

## Contenido
- `libreoffice_26.8.4-1~ubuntu16.04_amd64.deb` — Paquete `.deb` completo (`xz`, compatible con `dpkg 1.18.4`) almacenado mediante Git LFS por superar los 100 MB. Incluye Writer, Calc, Impress, Draw, Base, Math y el paquete de idioma español.
- `SHA256SUMS` — Suma de verificación SHA-256 del paquete `.deb`.
- `compat.c`, `compat_stat.c` y `build_libreoffice_deb.py` — Capa de compatibilidad (`liblibreoffice_xenial_compat.so`) y script de construcción del `.deb`.

## Adaptaciones realizadas
- **Runtime C++20 compatible con `GLIBC 2.23`:** incluye `libstdc++.so.6.0.32` (`GLIBCXX_3.4.32` / `CXXABI_1.3.14`) y `libgcc_s.so.1` compilados desde GCC `13.3.0` contra cabeceras de Ubuntu 16.04 (`GLIBC <= 2.18`).
- **FreeType 2.13.3 y NSS/NSPR compatibles:** incluye `libfreetype.so.6.20.2` compilado contra `GLIBC <= 2.14` (para Skia y PDFium) y bibliotecas NSS/NSPR compiladas contra `GLIBC <= 2.17`.
- **Capa `liblibreoffice_xenial_compat.so`:** implementa APIs de `GLIBC 2.25..2.34` (`stat*`/`lstat*`/`fstat*`/`mknod*`, `fcntl64`, `getrandom`, `getentropy`, `explicit_bzero`, `gettid`, `fdiv`, `memfd_create`, `copy_file_range`, `preadv64v2`/`pwritev64v2`, `close_range`, `closefrom`, `posix_spawn_file_actions_addclosefrom_np`, `pthread_cond_clockwait`, `sem_clockwait`, `__libc_single_threaded`) y shims GTK/GDK/ATK sobre `GTK 3.18.9` (`GdkSeat`, `GdkMonitor`, `gdk_window_move_to_rect`, `gtk_menu_popup_at_rect`, `gtk_popover_*`, `atk_object_*accessible_id`, `gtk_widget_get_focus_on_click` y `gtk_style_context_get*` para `min-width`/`min-height`).
- **Compatibilidad de diálogos e interfaz:** normaliza las etiquetas `.ui` de GTK `>= 3.20` a `3.18`, retira propiedades XML no soportadas por `GTK 3.18` (`constrain-to`, `propagate-natural-*`, `*-content-*`) y excluye plugins GTK4, Qt5/KF5 y Qt6, manteniendo los backends **GTK3** y **X11 (`gen`)**.
- **Sin conflictos con LibreOffice 5.x preinstalado:** utiliza `dpkg-divert` sobre los comandos principales en `/usr/bin` (`libreoffice`, `soffice`, `lowriter`, `localc`, `loimpress`, `lodraw`, `lobase`, `lomath`, `unopkg`) e instala `/usr/bin/libreoffice26.8`.

## Instalación en Ubuntu 16.04

Descarga directa sin necesidad de `git-lfs`:

```bash
wget https://github.com/Jercrox/LibreOffice_Ubuntu16.04/raw/main/libreoffice_26.8.4-1~ubuntu16.04_amd64.deb
sudo dpkg -i libreoffice_26.8.4-1~ubuntu16.04_amd64.deb
sudo apt-get install -f
```

Comprobar la suma SHA-256 (opcional):

```bash
sha256sum libreoffice_26.8.4-1~ubuntu16.04_amd64.deb
# 8f3dadc4ccf2972469970ec021fad947c9b03711e79d575d6613e67965805677  libreoffice_26.8.4-1~ubuntu16.04_amd64.deb
```

Verificar la versión desde la terminal:

```bash
libreoffice --version
```
