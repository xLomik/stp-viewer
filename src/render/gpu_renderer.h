// Render por GPU (Direct3D 11) fuera de pantalla: dibuja la misma imagen que
// renderMesh() y la lee de vuelta a un Framebuffer BGRA, asi los textos, marcas,
// enganches y el cubo de vistas siguen pintandose con GDI encima, sin cambios.
//
// Solo Windows. d3d11.dll y d3dcompiler_47.dll se cargan en tiempo de ejecucion:
// si falta cualquiera de las dos, o el driver falla, init()/render() devuelven
// false y el llamante vuelve al render por CPU.
#pragma once

#ifdef _WIN32

#include <memory>
#include <string>

#include "renderer.h"

namespace stp {

class GpuRenderer {
public:
    GpuRenderer();
    ~GpuRenderer();
    GpuRenderer(const GpuRenderer&) = delete;
    GpuRenderer& operator=(const GpuRenderer&) = delete;

    // Crea el dispositivo (hardware y, si no hay, WARP) y compila los shaders.
    bool init();
    // Sube la malla a la GPU; una vez por modelo, no por cuadro.
    bool upload(const Mesh& mesh);
    // Dibuja con la camara y el estilo dados y deja el resultado en out
    // (width x height, BGRA). false ante cualquier fallo del dispositivo.
    bool render(const Camera& camera, const RenderStyle& style, int width, int height,
                Framebuffer* out);

    // Tarjeta, tipo de driver y muestras de antialias; para diagnostico.
    std::string description() const;
    // Ultimo error (HRESULT o mensaje del compilador de shaders).
    const std::string& lastError() const;
    bool usingWarp() const;
    int sampleCount() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m;
};

// true si la variable de entorno STPVIEWER_NOGPU pide el render por CPU.
bool gpuDisabledByEnvironment();

}  // namespace stp

#endif  // _WIN32
