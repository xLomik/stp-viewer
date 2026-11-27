#!/usr/bin/env bash
# Compilacion cruzada desde Linux hacia Windows x64 con mingw-w64.
#   ./build.sh            -> todo (DLL, visor, herramientas)
#   ./build.sh native     -> solo la herramienta de linea de comandos para Linux
set -euo pipefail

cd "$(dirname "$0")"
mkdir -p build dist

CXX_WIN=${CXX_WIN:-x86_64-w64-mingw32-g++}
WINDRES=${WINDRES:-x86_64-w64-mingw32-windres}
STRIP=${STRIP:-x86_64-w64-mingw32-strip}

ENGINE="src/export/pdf_writer.cpp src/engine/features.cpp src/engine/freeform.cpp src/engine/parallel.cpp src/engine/markup.cpp src/engine/measure.cpp src/engine/planar.cpp src/engine/step_file.cpp src/engine/step_model.cpp src/engine/surfaces.cpp src/engine/tessellate.cpp src/render/renderer.cpp src/formats/model_loader.cpp src/formats/mesh_cache.cpp src/formats/mesh_formats.cpp src/formats/dxf.cpp src/formats/iges.cpp src/formats/embedded_preview.cpp src/ui/ribbon_layout.cpp src/ui/view_cube_math.cpp src/ui/recent_files.cpp src/ui/thumbnail_warmup.cpp"
FLAGS="-std=c++17 -O2 -Wall -Wextra -Wno-unused-parameter -Wno-delete-non-virtual-dtor"
VIEWER_UI="src/viewer/ui/theme.cpp src/viewer/ui/icons.cpp src/viewer/ui/commands.cpp src/viewer/ui/tooltip.cpp src/viewer/ui/popup_menu.cpp src/viewer/ui/ribbon.cpp src/viewer/ui/status_bar.cpp src/viewer/ui/side_panel.cpp src/viewer/ui/start_page.cpp src/viewer/ui/view_cube.cpp"
STATIC="-static -static-libgcc -static-libstdc++"
# Render por Direct3D 11 (solo Windows). d3d11.dll y d3dcompiler_47.dll se cargan
# en tiempo de ejecucion, asi que no hace falta enlazar nada mas.
GPU="src/render/gpu_renderer.cpp"
FLAGS="$FLAGS -pthread"
# Marca comun a todos los binarios de esta compilacion: invalida la cache de
# mallas de la anterior y deja que el visor y la DLL compartan entradas.
BUILD_STAMP=$(date -u +%Y%m%dT%H%M%SZ)-$$
FLAGS="$FLAGS -DSTP_BUILD_STAMP=\"$BUILD_STAMP\""

if [ "${1:-all}" = "test" ]; then
    g++ $FLAGS $ENGINE tests/unit_tests.cpp -o build/unit_tests
    ./build/unit_tests
    exit $?
fi

if [ "${1:-all}" = "native" ]; then
    g++ $FLAGS $ENGINE src/tools/steprender.cpp -o build/steprender
    echo "build/steprender"
    exit 0
fi

# Herramienta nativa: util para revisar el mallado sin Windows de por medio.
g++ $FLAGS $ENGINE src/tools/steprender.cpp -o build/steprender

# Manejador de miniaturas del Explorador (DLL COM).
$CXX_WIN $FLAGS -shared -o dist/StepShellExt.dll \
    src/shellext/dllmain.cpp src/shellext/thumbnail_provider.cpp \
    src/shellext/preview_handler.cpp src/viewer/scene_view.cpp $GPU src/viewer/image_view.cpp src/viewer/text_overlay.cpp src/viewer/markup_tools.cpp src/viewer/settings.cpp $VIEWER_UI $ENGINE \
    src/shellext/shellext.def \
    $STATIC -lole32 -loleaut32 -luuid -lshlwapi -lshell32 -ladvapi32 -lgdi32 -lgdiplus

# Visor 3D.
$WINDRES src/viewer/viewer.rc -O coff -o build/viewer.res
$CXX_WIN $FLAGS -municode -o dist/stpviewer.exe \
    src/viewer/main.cpp src/viewer/export.cpp src/viewer/scene_view.cpp $GPU src/viewer/image_view.cpp src/viewer/text_overlay.cpp src/viewer/markup_tools.cpp src/viewer/settings.cpp src/viewer/thumbnail_warmup_win.cpp $VIEWER_UI $ENGINE build/viewer.res \
    -mwindows $STATIC -lcomctl32 -lshlwapi -lole32 -loleaut32 -luuid -lgdi32 -luser32 \
    -lshell32 -lcomdlg32 -ladvapi32 -lgdiplus

# Bancos de pruebas de las rutas COM (opcionales, no se instalan).
$CXX_WIN $FLAGS -o dist/thumbtest.exe src/tools/thumbtest.cpp \
    $STATIC -lole32 -loleaut32 -luuid -lshlwapi -lgdi32 -luser32
$CXX_WIN $FLAGS -o dist/previewtest.exe src/tools/previewtest.cpp \
    $STATIC -lole32 -loleaut32 -luuid -lshlwapi -lgdi32 -luser32
# Compara el render por GPU con el de la CPU: gputest <modelo> <prefijo> [tamano].
$CXX_WIN $FLAGS -o dist/gputest.exe src/tools/gputest.cpp $GPU $ENGINE $STATIC -lole32

$STRIP dist/StepShellExt.dll dist/stpviewer.exe dist/thumbtest.exe dist/previewtest.exe \
    dist/gputest.exe || true

cp -f install/instalar.bat install/desinstalar.bat install/diagnostico.bat install/reparar_explorador.bat dist/ 2>/dev/null || true
ls -la dist
