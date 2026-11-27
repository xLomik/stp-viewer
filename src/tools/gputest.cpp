// Banco de prueba del render por GPU: dibuja el mismo modelo con la misma camara
// por CPU (renderMesh) y por Direct3D 11 (GpuRenderer), escribe las dos imagenes,
// los tiempos y cuanto se parecen. Sale con codigo distinto de cero si la GPU falla.
//   gputest <modelo> <prefijo_salida> [tamano] [--persp] [--wire] [--no-edges]
//           [--view=iso|top|front|right] [--ss=N]
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../engine/planar.h"
#include "../formats/formats.h"
#include "../render/gpu_renderer.h"
#include "../render/renderer.h"

namespace {

using Clock = std::chrono::steady_clock;

double msSince(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

bool writeBmp(const std::string& path, const stp::Framebuffer& fb) {
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    const int w = fb.width;
    const int h = fb.height;
    const std::uint32_t pixelBytes = static_cast<std::uint32_t>(w) * h * 4;
    const std::uint32_t headerSize = 14 + 40;
    auto u16 = [&](unsigned v) {
        std::fputc(v & 0xFF, f);
        std::fputc((v >> 8) & 0xFF, f);
    };
    auto u32 = [&](std::uint32_t v) {
        for (int i = 0; i < 4; ++i) std::fputc((v >> (8 * i)) & 0xFF, f);
    };
    std::fputc('B', f);
    std::fputc('M', f);
    u32(headerSize + pixelBytes);
    u16(0);
    u16(0);
    u32(headerSize);
    u32(40);
    u32(static_cast<std::uint32_t>(w));
    u32(static_cast<std::uint32_t>(h));
    u16(1);
    u16(32);
    u32(0);
    u32(pixelBytes);
    u32(2835);
    u32(2835);
    u32(0);
    u32(0);
    for (int y = h - 1; y >= 0; --y) {
        std::fwrite(&fb.pixels[static_cast<std::size_t>(y) * w], 4, w, f);
    }
    std::fclose(f);
    return true;
}

bool readFile(const std::string& path, std::string* out) {
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (!file) return false;
    std::fseek(file, 0, SEEK_END);
    const long size = std::ftell(file);
    std::fseek(file, 0, SEEK_SET);
    out->assign(static_cast<std::size_t>(std::max(0L, size)), '\0');
    const std::size_t got = out->empty() ? 0 : std::fread(&(*out)[0], 1, out->size(), file);
    std::fclose(file);
    out->resize(got);
    return got > 0;
}

// Mismos colores que SceneView::updateStyle() en el visor (sin tema del Explorador).
void viewerStyle(const stp::Mesh& mesh, bool plan2d, stp::RenderStyle* style) {
    if (plan2d) {
        style->backgroundTop = 0xFF1C232A;
        style->backgroundBottom = 0xFF1C232A;
    } else {
        style->backgroundTop = 0xFF33414F;
        style->backgroundBottom = 0xFF141A21;
    }
    const bool linesOnly = plan2d || !style->drawFaces || mesh.indices.empty();
    style->edgeColor = linesOnly ? 0xFFE3E9EF : 0xFF20282F;
    style->faceColor = linesOnly ? 0xFF3A4652 : 0xFFB9C4CC;
    style->edgeWidth = plan2d ? 1.25 : 1.1;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::printf("uso: gputest <modelo> <prefijo_salida> [tamano] [--persp] [--wire]"
                    " [--no-edges] [--view=iso|top|front|right] [--ss=N]\n");
        return 2;
    }
    const std::string input = argv[1];
    const std::string prefix = argv[2];
    int size = 900;
    bool persp = false, faces = true, edges = true;
    int supersample = 2;
    std::string view = "iso";
    for (int i = 3; i < argc; ++i) {
        if (std::strcmp(argv[i], "--persp") == 0) persp = true;
        else if (std::strcmp(argv[i], "--wire") == 0) faces = false;
        else if (std::strcmp(argv[i], "--no-edges") == 0) edges = false;
        else if (std::strncmp(argv[i], "--view=", 7) == 0) view = argv[i] + 7;
        else if (std::strncmp(argv[i], "--ss=", 5) == 0) supersample = std::atoi(argv[i] + 5);
        else if (argv[i][0] != '-') size = std::atoi(argv[i]);
    }
    size = std::max(16, std::min(8192, size));
    supersample = std::max(1, std::min(4, supersample));

    std::string bytes;
    if (!readFile(input, &bytes)) {
        std::printf("error: no se pudo leer %s\n", input.c_str());
        return 1;
    }
    std::string extension;
    const std::size_t dot = input.find_last_of('.');
    if (dot != std::string::npos) {
        extension = input.substr(dot);
        for (char& c : extension) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }

    stp::Mesh mesh;
    stp::LoadStats stats;
    std::string error;
    Clock::time_point start = Clock::now();
    if (!stp::loadModel(bytes.data(), bytes.size(), extension, &mesh, &error, &stats, 0.0008)) {
        std::printf("error: %s\n", error.c_str());
        return 1;
    }
    std::printf("modelo    : %zu triangulos, %zu aristas, %zu vertices (carga %.0f ms)\n",
                mesh.triangleCount(), mesh.edgeLines.size() / 2, mesh.positions.size(),
                msSince(start));

    // Camara del visor al abrir: isometrica encuadrada; un plano 2D, de frente.
    stp::Camera camera;
    camera.ortho = !persp;
    if (view == "top") {
        camera.yaw = -1.5707963;
        camera.pitch = 1.5533430;
    } else if (view == "front") {
        camera.yaw = -1.5707963;
        camera.pitch = 0.0;
    } else if (view == "right") {
        camera.yaw = 0.0;
        camera.pitch = 0.0;
    }
    const stp::PlanarInfo planar = stp::detectPlanar(mesh);
    const bool plan2d = planar.planar && view == "iso" && !persp;
    if (plan2d) {
        camera.fitPlanar(planar, 1.0, 1.06);
    } else {
        camera.fit(mesh.bounds, 1.0);
    }

    stp::RenderStyle style;
    style.drawFaces = faces;
    style.drawEdges = edges;
    viewerStyle(mesh, plan2d, &style);

    // --- CPU ------------------------------------------------------------------
    stp::Framebuffer cpu;
    style.supersample = supersample;
    start = Clock::now();
    stp::renderMesh(mesh, camera, style, size, size, &cpu);
    const double cpuFirst = msSince(start);
    const int cpuFrames = 5;
    double cpuAverage = 0.0, cpuFast = 0.0;
    {
        stp::Camera orbit = camera;
        stp::Framebuffer scratch;
        start = Clock::now();
        for (int i = 0; i < cpuFrames; ++i) {
            orbit.yaw += 0.01;
            stp::renderMesh(mesh, orbit, style, size, size, &scratch);
        }
        cpuAverage = msSince(start) / cpuFrames;
        // Calidad de arrastre del visor: una muestra por pixel.
        stp::RenderStyle fast = style;
        fast.supersample = 1;
        start = Clock::now();
        for (int i = 0; i < cpuFrames; ++i) {
            orbit.yaw += 0.01;
            stp::renderMesh(mesh, orbit, fast, size, size, &scratch);
        }
        cpuFast = msSince(start) / cpuFrames;
    }
    std::printf("cpu       : ss=%d primer cuadro %.1f ms, media %.1f ms; ss=1 media %.1f ms"
                " (%d cuadros)\n", supersample, cpuFirst, cpuAverage, cpuFast, cpuFrames);
    const std::string cpuPath = prefix + "_cpu.bmp";
    if (!writeBmp(cpuPath, cpu)) std::printf("error: no se pudo escribir %s\n", cpuPath.c_str());

    if (stp::gpuDisabledByEnvironment()) {
        std::printf("gpu       : desactivada por STPVIEWER_NOGPU\n");
        return 3;
    }

    // --- GPU ------------------------------------------------------------------
    stp::GpuRenderer gpu;
    start = Clock::now();
    if (!gpu.init()) {
        std::printf("gpu       : init fallo: %s\n", gpu.lastError().c_str());
        return 3;
    }
    const double initMs = msSince(start);
    std::printf("gpu       : %s (init %.0f ms)\n", gpu.description().c_str(), initMs);

    start = Clock::now();
    if (!gpu.upload(mesh)) {
        std::printf("gpu       : upload fallo: %s\n", gpu.lastError().c_str());
        return 3;
    }
    const double uploadMs = msSince(start);

    stp::Framebuffer frame;
    start = Clock::now();
    if (!gpu.render(camera, style, size, size, &frame)) {
        std::printf("gpu       : render fallo: %s\n", gpu.lastError().c_str());
        return 3;
    }
    const double firstMs = msSince(start);

    const int frames = 20;
    stp::Camera orbit = camera;
    stp::Framebuffer scratch;
    start = Clock::now();
    for (int i = 0; i < frames; ++i) {
        orbit.yaw += 0.01;
        if (!gpu.render(orbit, style, size, size, &scratch)) {
            std::printf("gpu       : render fallo en el cuadro %d: %s\n", i,
                        gpu.lastError().c_str());
            return 3;
        }
    }
    const double averageMs = msSince(start) / frames;
    std::printf("gpu       : subida %.1f ms, primer cuadro %.1f ms, media %.1f ms (%d cuadros,"
                " con lectura)\n", uploadMs, firstMs, averageMs, frames);
    const std::string gpuPath = prefix + "_gpu.bmp";
    if (!writeBmp(gpuPath, frame)) std::printf("error: no se pudo escribir %s\n", gpuPath.c_str());

    // --- Diferencia -------------------------------------------------------------
    double sum[3] = {0, 0, 0};
    std::size_t distant = 0;
    stp::Framebuffer diff;
    diff.resize(size, size);
    const std::size_t count = cpu.pixels.size();
    for (std::size_t i = 0; i < count; ++i) {
        const std::uint32_t a = cpu.pixels[i];
        const std::uint32_t b = frame.pixels[i];
        int worst = 0;
        std::uint32_t out = 0xFF000000u;
        for (int c = 0; c < 3; ++c) {
            const int d = std::abs(static_cast<int>((a >> (8 * c)) & 0xFF) -
                                   static_cast<int>((b >> (8 * c)) & 0xFF));
            sum[c] += d;
            worst = std::max(worst, d);
            out |= static_cast<std::uint32_t>(std::min(255, d * 4)) << (8 * c);
        }
        if (worst > 40) ++distant;
        diff.pixels[i] = out;
    }
    writeBmp(prefix + "_diff.bmp", diff);
    std::printf("diferencia: media abs B %.2f G %.2f R %.2f; pixeles con diferencia > 40: %.2f %%\n",
                sum[0] / count, sum[1] / count, sum[2] / count, 100.0 * distant / count);
    std::printf("velocidad : GPU %.1fx mas rapida que CPU ss=%d, %.1fx que CPU ss=1\n",
                cpuAverage / std::max(1e-3, averageMs), supersample,
                cpuFast / std::max(1e-3, averageMs));
    return 0;
}
