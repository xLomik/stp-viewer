// Render por Direct3D 11 fuera de pantalla. Reproduce renderMesh() (renderer.cpp):
// misma proyeccion que projectPoint(), mismo sombreado por vertice, mismo fondo
// en degradado y aristas que ganan a la cara sobre la que estan. La imagen se lee
// de vuelta a un Framebuffer y el resto del visor la trata igual que la de la CPU.
#ifdef _WIN32

#include "gpu_renderer.h"

#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

namespace stp {
namespace {

// Puntero COM minimo: libera solo, sin depender de WRL.
template <typename T>
class Com {
public:
    Com() = default;
    ~Com() { reset(); }
    Com(const Com&) = delete;
    Com& operator=(const Com&) = delete;

    void reset() {
        if (m_ptr) {
            m_ptr->Release();
            m_ptr = nullptr;
        }
    }
    T* get() const { return m_ptr; }
    T** put() {
        reset();
        return &m_ptr;
    }
    T* operator->() const { return m_ptr; }
    explicit operator bool() const { return m_ptr != nullptr; }

private:
    T* m_ptr = nullptr;
};

using CompileFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*,
                                   LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);

// Constantes por cuadro; cada campo es un float4 (registro de 16 bytes).
struct FrameConstants {
    float rowR[4];       // xyz: eje derecho de la camara; w: x del centro de la malla en vista
    float rowU[4];       // xyz: eje arriba; w: y del centro
    float rowF[4];       // xyz: eje adelante; w: z del centro (distancia al ojo)
    float proj[4];       // escala x, escala y; orto: z lejano relativo, 1/rango; persp: near
    float params[4];     // x: 1 si orto; y: sesgo de aristas; z: 1/1.0008; w: desplazo orto
    float faceColor[4];
    float edgeColor[4];
    float bgTop[4];
    float bgBottom[4];
    float keyLight[4];
    float fillLight[4];
    float screen[4];     // x: 1/(alto-1); y, z: ancho y alto; w: medio grosor de arista
};
static_assert(sizeof(FrameConstants) % 16 == 0, "cbuffer de 16 bytes");

// Las coordenadas llegan relativas al centro de la malla (q). La vista es la de
// Camera: x = dot(p - ojo, derecha), y = dot(p - ojo, arriba), z = dot(p - ojo, adelante).
// La profundidad va invertida (cerca = 1) en un buffer float: precision de sobra
// aunque el plano cercano sea el diminuto de la CPU.
const char kShaderSource[] = R"HLSL(
cbuffer Frame : register(b0) {
    float4 rowR;
    float4 rowU;
    float4 rowF;
    float4 proj;
    float4 params;
    float4 faceColor;
    float4 edgeColor;
    float4 bgTop;
    float4 bgBottom;
    float4 keyLight;
    float4 fillLight;
    float4 screen;
};

// Punto en vista: x, y, z relativa al centro de la malla (zr) y z absoluta.
float4 toView(float3 q) {
    float zr = dot(q, rowF.xyz);
    return float4(dot(q, rowR.xyz) + rowR.w, dot(q, rowU.xyz) + rowU.w, zr, zr + rowF.w);
}

float4 projectFace(float3 q) {
    float4 v = toView(q);
    if (params.x > 0.5) {
        // Ortografica: z lineal entre los planos que encierran la malla.
        return float4(v.x * proj.x, v.y * proj.y, (proj.z - v.z) * proj.w, 1.0);
    }
    // Perspectiva: profundidad near / z, sin plano lejano.
    return float4(v.x * proj.x, v.y * proj.y, proj.z, v.w);
}

// La arista se acerca a la camara como en la CPU: (z - sesgo) / 1.0008, y asi
// gana a la cara sobre la que esta.
float edgeDepth(float4 v) {
    if (params.x > 0.5) return (proj.z - (v.z * params.z + params.w)) * proj.w;
    float zd = (v.w - params.y) * params.z;
    if (zd <= proj.z) return 1.0;
    return proj.z / zd;
}

float2 toNdc(float4 v) {
    float2 p = float2(v.x * proj.x, v.y * proj.y);
    if (params.x < 0.5) p = p / v.w;
    return p;
}

float3 shade(float3 nc) {
    float len = length(nc);
    float3 n = float3(0.0, 0.0, 1.0);
    if (len > 1e-30) n = nc / len;
    float kd = abs(dot(n, keyLight.xyz));
    float kf = abs(dot(n, fillLight.xyz));
    float rim = 1.0 - min(1.0, abs(n.z));
    float rim3 = rim * rim * rim;
    float base = 0.20 + 0.68 * kd + 0.22 * kf;
    float kd2 = kd * kd;
    float kd4 = kd2 * kd2;
    float kd8 = kd4 * kd4;
    float kd16 = kd8 * kd8;
    float kd32 = kd16 * kd16;
    float spec = kd32 * kd8 * 0.45;
    return faceColor.rgb * base + spec + rim3 * float3(0.10, 0.11, 0.13);
}

struct FaceIn {
    float3 pos : POSITION;
    float3 nrm : NORMAL;
};

struct FaceOut {
    float4 pos : SV_Position;
    INTERP float3 color : COLOR0;
};

FaceOut vsFace(FaceIn i) {
    FaceOut o;
    o.pos = projectFace(i.pos);
    o.color = shade(float3(dot(i.nrm, rowR.xyz), dot(i.nrm, rowU.xyz), dot(i.nrm, rowF.xyz)));
    return o;
}

float4 psFace(FaceOut i) : SV_Target {
    return float4(saturate(i.color), 1.0);
}

// Cada segmento es una instancia; sus 4 vertices forman un rectangulo de
// screen.w * 2 pixeles de ancho con extremos cuadrados, como el pincel de la CPU.
// Las lineas nativas de D3D cambian de grosor segun el driver; esto no.
struct EdgeIn {
    float3 a : POSITION0;
    float3 b : POSITION1;
    uint corner : SV_VertexID;
};

float4 vsEdge(EdgeIn i) : SV_Position {
    float4 va = toView(i.a);
    float4 vb = toView(i.b);
    if (params.x < 0.5) {
        // Recorte contra el plano cercano, igual que clipSegment() de la CPU.
        float nearZ = proj.z;
        if (va.w <= nearZ && vb.w <= nearZ) return float4(0.0, 0.0, -1.0, 1.0);
        if (va.w < nearZ) {
            va = lerp(va, vb, (nearZ - va.w) / (vb.w - va.w));
        } else if (vb.w < nearZ) {
            vb = lerp(vb, va, (nearZ - vb.w) / (va.w - vb.w));
        }
    }
    float2 na = toNdc(va);
    float2 nb = toNdc(vb);
    float2 pixel = float2(0.5 * screen.y, -0.5 * screen.z);  // NDC -> pixeles
    float2 d = (nb - na) * pixel;
    float len = length(d);
    float2 dir = float2(1.0, 0.0);
    if (len > 1e-6) dir = d / len;
    float2 side = float2(-dir.y, dir.x);
    float endB = (float)(i.corner / 2);
    float sideSign = (float)(i.corner % 2) * 2.0 - 1.0;
    float2 offset = (side * sideSign + dir * (endB * 2.0 - 1.0)) * screen.w;
    float2 base = lerp(na, nb, endB);
    float depth = lerp(edgeDepth(va), edgeDepth(vb), endB);
    return float4(base + offset / pixel, depth, 1.0);
}

float4 psEdge(float4 pos : SV_Position) : SV_Target {
    return float4(edgeColor.rgb, 1.0);
}

float4 vsBack(uint id : SV_VertexID) : SV_Position {
    float x = -1.0;
    float y = 1.0;
    if (id == 1) x = 3.0;
    if (id == 2) y = -3.0;
    return float4(x, y, 0.0, 1.0);
}

float4 psBack(float4 pos : SV_Position) : SV_Target {
    float t = saturate((pos.y - 0.5) * screen.x);
    return float4(lerp(bgTop.rgb, bgBottom.rgb, t), 1.0);
}
)HLSL";

void setColor(float* dst, std::uint32_t argb) {
    dst[0] = ((argb >> 16) & 0xFF) / 255.0f;
    dst[1] = ((argb >> 8) & 0xFF) / 255.0f;
    dst[2] = (argb & 0xFF) / 255.0f;
    dst[3] = 1.0f;
}

void setRow(float* dst, const Vec3& v, double w) {
    dst[0] = static_cast<float>(v.x);
    dst[1] = static_cast<float>(v.y);
    dst[2] = static_cast<float>(v.z);
    dst[3] = static_cast<float>(w);
}

// Las DLL del sistema se buscan solo en System32: el visor abre archivos de
// cualquier carpeta y no debe cargar una DLL plantada junto a ellos.
HMODULE loadSystemLibrary(const wchar_t* name) {
    HMODULE module = LoadLibraryExW(name, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module && GetLastError() == ERROR_INVALID_PARAMETER) {
        // Windows 7 sin la actualizacion KB2533623 no conoce la bandera.
        module = LoadLibraryW(name);
    }
    return module;
}

std::string narrow(const wchar_t* text) {
    std::string out;
    for (const wchar_t* p = text; *p; ++p) out.push_back(*p < 128 ? static_cast<char>(*p) : '?');
    return out;
}

}  // namespace

struct GpuRenderer::Impl {
    HMODULE d3d11 = nullptr;
    D3D_DRIVER_TYPE driver = D3D_DRIVER_TYPE_UNKNOWN;
    D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_10_0;
    Com<ID3D11Device> device;
    Com<ID3D11DeviceContext> context;

    Com<ID3D11VertexShader> vsFace, vsEdge, vsBack;
    Com<ID3D11PixelShader> psFace, psEdge, psBack;
    Com<ID3D11InputLayout> faceLayout, edgeLayout;
    Com<ID3D11Buffer> constants;
    Com<ID3D11RasterizerState> rasterizer;
    Com<ID3D11DepthStencilState> depthFaces, depthEdges, depthOff;

    // Malla subida.
    Com<ID3D11Buffer> faceVertices, faceIndices, edgeVertices;
    UINT indexCount = 0;
    UINT edgeVertexCount = 0;
    Vec3 center;
    double radius = 0.0;
    double edgeBias = 0.0;

    // Destinos de render; se reusan mientras el tamano no cambie.
    DXGI_FORMAT colorFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
    bool swapRedBlue = false;
    UINT samples = 1;
    int targetWidth = 0;
    int targetHeight = 0;
    Com<ID3D11Texture2D> colorTexture, depthTexture, resolveTexture, stagingTexture;
    Com<ID3D11RenderTargetView> colorView;
    Com<ID3D11DepthStencilView> depthView;

    std::string error;
    std::string adapter;

    bool fail(HRESULT hr, const char* what) {
        char buffer[160];
        std::snprintf(buffer, sizeof(buffer), "%s: HRESULT 0x%08lX", what,
                      static_cast<unsigned long>(hr));
        error = buffer;
        return false;
    }

    bool createDevice();
    bool compileShaders();
    bool createStates();
    bool ensureTargets(int width, int height);
    void releaseTargets() {
        colorView.reset();
        depthView.reset();
        colorTexture.reset();
        depthTexture.reset();
        resolveTexture.reset();
        stagingTexture.reset();
        targetWidth = targetHeight = 0;
    }
    void releaseMesh() {
        faceVertices.reset();
        faceIndices.reset();
        edgeVertices.reset();
        indexCount = 0;
        edgeVertexCount = 0;
    }

    ~Impl() {
        if (context) context->ClearState();
        releaseTargets();
        releaseMesh();
        // d3d11.dll queda cargada a proposito: liberarla con hilos del driver
        // aun vivos puede tumbar el proceso anfitrion (prevhost del Explorador).
    }
};

bool GpuRenderer::Impl::createDevice() {
    d3d11 = loadSystemLibrary(L"d3d11.dll");
    if (!d3d11) {
        error = "no se encontro d3d11.dll";
        return false;
    }
    auto create = reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(
        reinterpret_cast<void*>(GetProcAddress(d3d11, "D3D11CreateDevice")));
    if (!create) {
        error = "d3d11.dll sin D3D11CreateDevice";
        return false;
    }
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
                                        D3D_FEATURE_LEVEL_10_0};
    const UINT flags = D3D11_CREATE_DEVICE_SINGLETHREADED;
    HRESULT hr = E_FAIL;
    // Primero la tarjeta; sin ella (o sin driver) WARP, que sigue siendo mas rapido
    // que el raster propio en mallas grandes porque usa todos los nucleos y SIMD.
    for (D3D_DRIVER_TYPE type : {D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP}) {
        hr = create(nullptr, type, nullptr, flags, levels, ARRAYSIZE(levels), D3D11_SDK_VERSION,
                    device.put(), &level, context.put());
        if (SUCCEEDED(hr)) {
            driver = type;
            break;
        }
    }
    if (FAILED(hr)) return fail(hr, "D3D11CreateDevice");

    Com<IDXGIDevice> dxgi;
    if (SUCCEEDED(device->QueryInterface(__uuidof(IDXGIDevice),
                                         reinterpret_cast<void**>(dxgi.put())))) {
        Com<IDXGIAdapter> card;
        DXGI_ADAPTER_DESC desc = {};
        if (SUCCEEDED(dxgi->GetAdapter(card.put())) && SUCCEEDED(card->GetDesc(&desc))) {
            adapter = narrow(desc.Description);
        }
    }

    // BGRA es lo que espera el Framebuffer; si el driver no lo dibuja, RGBA y se
    // cambian los canales al leer.
    UINT support = 0;
    if (FAILED(device->CheckFormatSupport(DXGI_FORMAT_B8G8R8A8_UNORM, &support)) ||
        !(support & D3D11_FORMAT_SUPPORT_RENDER_TARGET)) {
        colorFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
        swapRedBlue = true;
    }
    // 4x MSAA si el color y la profundidad lo admiten; si no, una muestra.
    UINT colorQuality = 0, depthQuality = 0;
    if (SUCCEEDED(device->CheckMultisampleQualityLevels(colorFormat, 4, &colorQuality)) &&
        SUCCEEDED(device->CheckMultisampleQualityLevels(DXGI_FORMAT_D32_FLOAT, 4, &depthQuality)) &&
        colorQuality > 0 && depthQuality > 0) {
        samples = 4;
    }
    return true;
}

bool GpuRenderer::Impl::compileShaders() {
    HMODULE compiler = loadSystemLibrary(L"d3dcompiler_47.dll");
    if (!compiler) {
        error = "no se encontro d3dcompiler_47.dll";
        return false;
    }
    auto compile =
        reinterpret_cast<CompileFn>(reinterpret_cast<void*>(GetProcAddress(compiler, "D3DCompile")));
    if (!compile) {
        FreeLibrary(compiler);
        error = "d3dcompiler_47.dll sin D3DCompile";
        return false;
    }

    struct Entry {
        const char* name;
        const char* target;
        Com<ID3DBlob> code;
    };
    Entry entries[6] = {{"vsFace", "vs_4_0", {}}, {"psFace", "ps_4_0", {}},
                        {"vsEdge", "vs_4_0", {}}, {"psEdge", "ps_4_0", {}},
                        {"vsBack", "vs_4_0", {}}, {"psBack", "ps_4_0", {}}};

    // El color se interpola lineal en pantalla, como la CPU. Si el compilador no
    // conoce el modificador se compila sin el (solo cambia algo en perspectiva).
    bool ok = false;
    for (const char* interp : {"noperspective", ""}) {
        const D3D_SHADER_MACRO macros[] = {{"INTERP", interp}, {nullptr, nullptr}};
        ok = true;
        for (Entry& entry : entries) {
            Com<ID3DBlob> messages;
            const HRESULT hr =
                compile(kShaderSource, sizeof(kShaderSource) - 1, "stp_gpu.hlsl", macros, nullptr,
                        entry.name, entry.target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
                        entry.code.put(), messages.put());
            if (FAILED(hr)) {
                error = std::string("D3DCompile ") + entry.name;
                if (messages) {
                    error += ": ";
                    error.append(static_cast<const char*>(messages->GetBufferPointer()),
                                 messages->GetBufferSize());
                }
                ok = false;
                break;
            }
        }
        if (ok) break;
    }

    HRESULT hr = S_OK;
    if (ok) {
        auto blob = [&](int i) { return entries[i].code->GetBufferPointer(); };
        auto size = [&](int i) { return entries[i].code->GetBufferSize(); };
        const D3D11_INPUT_ELEMENT_DESC faceElements[] = {
            {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0}};
        // Las aristas van de a pares consecutivos: cada par es una instancia.
        const D3D11_INPUT_ELEMENT_DESC edgeElements[] = {
            {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_INSTANCE_DATA, 1},
            {"POSITION", 1, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D11_INPUT_PER_INSTANCE_DATA, 1}};
        if (SUCCEEDED(hr)) hr = device->CreateVertexShader(blob(0), size(0), nullptr, vsFace.put());
        if (SUCCEEDED(hr)) hr = device->CreatePixelShader(blob(1), size(1), nullptr, psFace.put());
        if (SUCCEEDED(hr)) hr = device->CreateVertexShader(blob(2), size(2), nullptr, vsEdge.put());
        if (SUCCEEDED(hr)) hr = device->CreatePixelShader(blob(3), size(3), nullptr, psEdge.put());
        if (SUCCEEDED(hr)) hr = device->CreateVertexShader(blob(4), size(4), nullptr, vsBack.put());
        if (SUCCEEDED(hr)) hr = device->CreatePixelShader(blob(5), size(5), nullptr, psBack.put());
        if (SUCCEEDED(hr)) {
            hr = device->CreateInputLayout(faceElements, 2, blob(0), size(0), faceLayout.put());
        }
        if (SUCCEEDED(hr)) {
            hr = device->CreateInputLayout(edgeElements, 2, blob(2), size(2), edgeLayout.put());
        }
        if (FAILED(hr)) fail(hr, "crear shaders");
    }
    // Los blobs son del compilador: se sueltan antes de descargar la DLL.
    for (Entry& entry : entries) entry.code.reset();
    FreeLibrary(compiler);
    return ok && SUCCEEDED(hr);
}

bool GpuRenderer::Impl::createStates() {
    D3D11_BUFFER_DESC cb = {};
    cb.ByteWidth = sizeof(FrameConstants);
    cb.Usage = D3D11_USAGE_DEFAULT;
    cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    HRESULT hr = device->CreateBuffer(&cb, nullptr, constants.put());
    if (FAILED(hr)) return fail(hr, "CreateBuffer constantes");

    // Sin descarte de caras: la CPU tampoco descarta y las normales no siempre
    // apuntan hacia fuera.
    D3D11_RASTERIZER_DESC rs = {};
    rs.FillMode = D3D11_FILL_SOLID;
    rs.CullMode = D3D11_CULL_NONE;
    rs.DepthClipEnable = TRUE;
    rs.MultisampleEnable = samples > 1 ? TRUE : FALSE;
    hr = device->CreateRasterizerState(&rs, rasterizer.put());
    if (FAILED(hr)) return fail(hr, "CreateRasterizerState");

    D3D11_DEPTH_STENCIL_DESC ds = {};
    ds.DepthEnable = TRUE;
    ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    ds.DepthFunc = D3D11_COMPARISON_GREATER;  // profundidad invertida
    hr = device->CreateDepthStencilState(&ds, depthFaces.put());
    if (FAILED(hr)) return fail(hr, "CreateDepthStencilState caras");
    ds.DepthFunc = D3D11_COMPARISON_GREATER_EQUAL;
    hr = device->CreateDepthStencilState(&ds, depthEdges.put());
    if (FAILED(hr)) return fail(hr, "CreateDepthStencilState aristas");
    ds.DepthEnable = FALSE;
    ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    hr = device->CreateDepthStencilState(&ds, depthOff.put());
    if (FAILED(hr)) return fail(hr, "CreateDepthStencilState fondo");
    return true;
}

bool GpuRenderer::Impl::ensureTargets(int width, int height) {
    if (colorView && width == targetWidth && height == targetHeight) return true;
    releaseTargets();

    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = static_cast<UINT>(width);
    desc.Height = static_cast<UINT>(height);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = colorFormat;
    desc.SampleDesc.Count = samples;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    HRESULT hr = device->CreateTexture2D(&desc, nullptr, colorTexture.put());
    if (FAILED(hr)) return fail(hr, "CreateTexture2D color");
    hr = device->CreateRenderTargetView(colorTexture.get(), nullptr, colorView.put());
    if (FAILED(hr)) return fail(hr, "CreateRenderTargetView");

    D3D11_TEXTURE2D_DESC depth = desc;
    depth.Format = DXGI_FORMAT_D32_FLOAT;
    depth.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    hr = device->CreateTexture2D(&depth, nullptr, depthTexture.put());
    if (FAILED(hr)) return fail(hr, "CreateTexture2D profundidad");
    hr = device->CreateDepthStencilView(depthTexture.get(), nullptr, depthView.put());
    if (FAILED(hr)) return fail(hr, "CreateDepthStencilView");

    D3D11_TEXTURE2D_DESC single = desc;
    single.SampleDesc.Count = 1;
    if (samples > 1) {
        hr = device->CreateTexture2D(&single, nullptr, resolveTexture.put());
        if (FAILED(hr)) return fail(hr, "CreateTexture2D resolver");
    }
    D3D11_TEXTURE2D_DESC staging = single;
    staging.Usage = D3D11_USAGE_STAGING;
    staging.BindFlags = 0;
    staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    hr = device->CreateTexture2D(&staging, nullptr, stagingTexture.put());
    if (FAILED(hr)) return fail(hr, "CreateTexture2D lectura");

    targetWidth = width;
    targetHeight = height;
    return true;
}

GpuRenderer::GpuRenderer() : m(new Impl) {}

GpuRenderer::~GpuRenderer() = default;

bool GpuRenderer::init() {
    if (m->device) return true;
    if (!m->createDevice() || !m->compileShaders() || !m->createStates()) {
        m->context.reset();
        m->device.reset();
        return false;
    }
    return true;
}

bool GpuRenderer::upload(const Mesh& mesh) {
    if (!m->device) return false;
    m->releaseMesh();

    // Centro y radio de lo que se va a dibujar: las posiciones viajan en float
    // relativas al centro, asi un modelo lejos del origen no pierde precision.
    BBox box;
    for (const Vec3& p : mesh.positions) box.add(p);
    for (const Vec3& p : mesh.edgeLines) box.add(p);
    if (!box.valid()) {
        m->center = Vec3();
        m->radius = 0.0;
        return true;  // nada que dibujar
    }
    m->center = box.center();
    m->radius = box.diagonal() * 0.5;
    // Mismo sesgo que la CPU (renderer.cpp), sacado de los limites de la malla.
    m->edgeBias = mesh.bounds.diagonal() * 1e-4;

    // Un buffer de D3D11 no pasa de 2 GB y muchos drivers piden bastante menos;
    // si no entra, falla y el visor sigue por CPU.
    const std::size_t maxBytes = 0x7FFFFFFFu;
    const Vec3 c = m->center;

    const std::size_t indexCount = mesh.indices.size() / 3 * 3;
    if (indexCount > 0 && !mesh.positions.empty()) {
        const std::size_t count = mesh.positions.size();
        if (count * 24 > maxBytes || indexCount * 4 > maxBytes) {
            m->error = "malla demasiado grande para un buffer";
            return false;
        }
        std::vector<float> vertices(count * 6);
        const bool hasNormals = mesh.normals.size() >= count;
        for (std::size_t i = 0; i < count; ++i) {
            const Vec3& p = mesh.positions[i];
            const Vec3 n = hasNormals ? mesh.normals[i] : Vec3(0, 0, 1);
            float* v = &vertices[i * 6];
            v[0] = static_cast<float>(p.x - c.x);
            v[1] = static_cast<float>(p.y - c.y);
            v[2] = static_cast<float>(p.z - c.z);
            v[3] = static_cast<float>(n.x);
            v[4] = static_cast<float>(n.y);
            v[5] = static_cast<float>(n.z);
        }
        D3D11_BUFFER_DESC desc = {};
        desc.ByteWidth = static_cast<UINT>(vertices.size() * sizeof(float));
        desc.Usage = D3D11_USAGE_IMMUTABLE;
        desc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        D3D11_SUBRESOURCE_DATA data = {};
        data.pSysMem = vertices.data();
        HRESULT hr = m->device->CreateBuffer(&desc, &data, m->faceVertices.put());
        if (FAILED(hr)) return m->fail(hr, "CreateBuffer vertices");

        desc.ByteWidth = static_cast<UINT>(indexCount * sizeof(std::uint32_t));
        desc.BindFlags = D3D11_BIND_INDEX_BUFFER;
        data.pSysMem = mesh.indices.data();
        hr = m->device->CreateBuffer(&desc, &data, m->faceIndices.put());
        if (FAILED(hr)) return m->fail(hr, "CreateBuffer indices");
        m->indexCount = static_cast<UINT>(indexCount);
    }

    const std::size_t edgeCount = mesh.edgeLines.size() / 2 * 2;
    if (edgeCount > 0) {
        if (edgeCount * 12 > maxBytes) {
            m->error = "demasiadas aristas para un buffer";
            return false;
        }
        std::vector<float> vertices(edgeCount * 3);
        for (std::size_t i = 0; i < edgeCount; ++i) {
            const Vec3& p = mesh.edgeLines[i];
            vertices[i * 3 + 0] = static_cast<float>(p.x - c.x);
            vertices[i * 3 + 1] = static_cast<float>(p.y - c.y);
            vertices[i * 3 + 2] = static_cast<float>(p.z - c.z);
        }
        D3D11_BUFFER_DESC desc = {};
        desc.ByteWidth = static_cast<UINT>(vertices.size() * sizeof(float));
        desc.Usage = D3D11_USAGE_IMMUTABLE;
        desc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        D3D11_SUBRESOURCE_DATA data = {};
        data.pSysMem = vertices.data();
        const HRESULT hr = m->device->CreateBuffer(&desc, &data, m->edgeVertices.put());
        if (FAILED(hr)) return m->fail(hr, "CreateBuffer aristas");
        m->edgeVertexCount = static_cast<UINT>(edgeCount);
    }
    return true;
}

bool GpuRenderer::render(const Camera& camera, const RenderStyle& style, int width, int height,
                         Framebuffer* out) {
    if (!m->device || !out || width <= 0 || height <= 0) return false;
    const HRESULT removed = m->device->GetDeviceRemovedReason();
    if (FAILED(removed)) return m->fail(removed, "dispositivo perdido");
    if (!m->ensureTargets(width, height)) return false;

    ID3D11DeviceContext* ctx = m->context.get();

    // --- Constantes: la misma camara que projectPoint() -----------------------
    const Vec3 eye = camera.eye();
    const Vec3 right = camera.right();
    const Vec3 up = camera.up();
    const Vec3 fwd = camera.forward();
    const Vec3 toCenter = m->center - eye;
    const double cx = dot(toCenter, right);
    const double cy = dot(toCenter, up);
    const double cz = dot(toCenter, fwd);
    const double aspect = static_cast<double>(width) / height;

    FrameConstants k = {};
    setRow(k.rowR, right, cx);
    setRow(k.rowU, up, cy);
    setRow(k.rowF, fwd, cz);
    const double edgeScale = 1.0 / 1.0008;
    if (camera.ortho) {
        const double halfH = camera.orthoHeight * 0.5;
        const double halfW = halfH * aspect;
        // Desplazamiento de las aristas (z - sesgo) / 1.0008 medido desde el centro.
        const double shift = cz * (edgeScale - 1.0) - m->edgeBias * edgeScale;
        // La CPU en ortografica dibuja todo, incluso lo que queda detras del ojo:
        // los planos se ponen alrededor de la malla, nunca recortan nada.
        double reach = m->radius * 1.01 + std::fabs(shift) + m->edgeBias + 1e-9 * (1.0 + std::fabs(cz));
        if (!(reach > 0)) reach = 1.0;
        k.proj[0] = static_cast<float>(halfW > 0 ? 1.0 / halfW : 1.0);
        k.proj[1] = static_cast<float>(halfH > 0 ? 1.0 / halfH : 1.0);
        k.proj[2] = static_cast<float>(reach);
        k.proj[3] = static_cast<float>(1.0 / (2.0 * reach));
        k.params[0] = 1.0f;
        k.params[3] = static_cast<float>(shift);
    } else {
        const double tanHalf = std::tan(camera.fov * 0.5);
        k.proj[0] = static_cast<float>(1.0 / (tanHalf * aspect));
        k.proj[1] = static_cast<float>(1.0 / tanHalf);
        // Mismo plano cercano que la CPU; sin plano lejano.
        k.proj[2] = static_cast<float>(std::max(1e-7, camera.distance * 1e-4));
        k.proj[3] = 0.0f;
        k.params[0] = 0.0f;
    }
    k.params[1] = static_cast<float>(m->edgeBias);
    k.params[2] = static_cast<float>(edgeScale);
    setColor(k.faceColor, style.faceColor);
    setColor(k.edgeColor, style.edgeColor);
    setColor(k.bgTop, style.backgroundTop);
    setColor(k.bgBottom, style.backgroundBottom);
    setRow(k.keyLight, normalize(Vec3(-0.35, 0.45, -1.0)), 0.0);
    setRow(k.fillLight, normalize(Vec3(0.6, -0.25, -0.6)), 0.0);
    k.screen[0] = height > 1 ? 1.0f / static_cast<float>(height - 1) : 0.0f;
    k.screen[1] = static_cast<float>(width);
    k.screen[2] = static_cast<float>(height);
    // Grosor pedido en pixeles de salida (1.1 en 3D, 1.25 en planos); el MSAA
    // suaviza el borde como lo hace el supermuestreo de la CPU.
    k.screen[3] = static_cast<float>(std::max(0.5, style.edgeWidth) * 0.5);
    ctx->UpdateSubresource(m->constants.get(), 0, nullptr, &k, 0, 0);

    // --- Dibujo ----------------------------------------------------------------
    ID3D11RenderTargetView* rtv = m->colorView.get();
    ctx->OMSetRenderTargets(1, &rtv, m->depthView.get());
    const float clear[4] = {0, 0, 0, style.transparentBackground ? 0.0f : 1.0f};
    ctx->ClearRenderTargetView(rtv, clear);
    ctx->ClearDepthStencilView(m->depthView.get(), D3D11_CLEAR_DEPTH, 0.0f, 0);

    D3D11_VIEWPORT viewport = {};
    viewport.Width = static_cast<float>(width);
    viewport.Height = static_cast<float>(height);
    viewport.MaxDepth = 1.0f;
    ctx->RSSetViewports(1, &viewport);
    ctx->RSSetState(m->rasterizer.get());
    ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFu);
    ID3D11Buffer* cb = m->constants.get();
    ctx->VSSetConstantBuffers(0, 1, &cb);
    ctx->PSSetConstantBuffers(0, 1, &cb);

    if (!style.transparentBackground) {
        ctx->OMSetDepthStencilState(m->depthOff.get(), 0);
        ctx->IASetInputLayout(nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(m->vsBack.get(), nullptr, 0);
        ctx->PSSetShader(m->psBack.get(), nullptr, 0);
        ctx->Draw(3, 0);
    }

    if (style.drawFaces && m->indexCount > 0) {
        const UINT stride = 24, offset = 0;
        ID3D11Buffer* vb = m->faceVertices.get();
        ctx->OMSetDepthStencilState(m->depthFaces.get(), 0);
        ctx->IASetInputLayout(m->faceLayout.get());
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
        ctx->IASetIndexBuffer(m->faceIndices.get(), DXGI_FORMAT_R32_UINT, 0);
        ctx->VSSetShader(m->vsFace.get(), nullptr, 0);
        ctx->PSSetShader(m->psFace.get(), nullptr, 0);
        ctx->DrawIndexed(m->indexCount, 0, 0);
    }

    // Aristas despues de las caras, como en la CPU: se comparan con la
    // profundidad final de las caras.
    if (style.drawEdges && m->edgeVertexCount > 0) {
        const UINT stride = 24, offset = 0;
        ID3D11Buffer* vb = m->edgeVertices.get();
        ctx->OMSetDepthStencilState(m->depthEdges.get(), 0);
        ctx->IASetInputLayout(m->edgeLayout.get());
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        ctx->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
        ctx->VSSetShader(m->vsEdge.get(), nullptr, 0);
        ctx->PSSetShader(m->psEdge.get(), nullptr, 0);
        ctx->DrawInstanced(4, m->edgeVertexCount / 2, 0, 0);
    }

    // --- Lectura ---------------------------------------------------------------
    if (m->samples > 1) {
        ctx->ResolveSubresource(m->resolveTexture.get(), 0, m->colorTexture.get(), 0,
                                m->colorFormat);
        ctx->CopyResource(m->stagingTexture.get(), m->resolveTexture.get());
    } else {
        ctx->CopyResource(m->stagingTexture.get(), m->colorTexture.get());
    }

    D3D11_MAPPED_SUBRESOURCE mapped = {};
    const HRESULT hr = ctx->Map(m->stagingTexture.get(), 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr)) return m->fail(hr, "Map");

    if (out->width != width || out->height != height ||
        out->pixels.size() != static_cast<std::size_t>(width) * height) {
        out->resize(width, height);
    }
    const bool transparent = style.transparentBackground;
    for (int y = 0; y < height; ++y) {
        const auto* src = reinterpret_cast<const std::uint32_t*>(
            static_cast<const std::uint8_t*>(mapped.pData) + static_cast<std::size_t>(y) * mapped.RowPitch);
        std::uint32_t* dst = &out->pixels[static_cast<std::size_t>(y) * width];
        if (!m->swapRedBlue) {
            std::memcpy(dst, src, static_cast<std::size_t>(width) * 4);
        } else {
            for (int x = 0; x < width; ++x) {
                const std::uint32_t c = src[x];
                dst[x] = (c & 0xFF00FF00u) | ((c >> 16) & 0xFFu) | ((c & 0xFFu) << 16);
            }
        }
        if (!transparent) {
            for (int x = 0; x < width; ++x) dst[x] |= 0xFF000000u;
        }
    }
    ctx->Unmap(m->stagingTexture.get(), 0);
    return true;
}

std::string GpuRenderer::description() const {
    if (!m->device) return "sin dispositivo";
    const char* level = "10_0";
    if (m->level == D3D_FEATURE_LEVEL_11_0) level = "11_0";
    else if (m->level == D3D_FEATURE_LEVEL_10_1) level = "10_1";
    char buffer[96];
    std::snprintf(buffer, sizeof(buffer), " (%s, nivel %s, %ux MSAA%s)",
                  m->driver == D3D_DRIVER_TYPE_WARP ? "WARP" : "hardware", level, m->samples,
                  m->swapRedBlue ? ", RGBA" : "");
    return (m->adapter.empty() ? std::string("adaptador desconocido") : m->adapter) + buffer;
}

const std::string& GpuRenderer::lastError() const { return m->error; }

bool GpuRenderer::usingWarp() const { return m->driver == D3D_DRIVER_TYPE_WARP; }

int GpuRenderer::sampleCount() const { return static_cast<int>(m->samples); }

bool gpuDisabledByEnvironment() {
    wchar_t value[16] = {};
    const DWORD length = GetEnvironmentVariableW(L"STPVIEWER_NOGPU", value, 16);
    if (length == 0) return false;
    // Cualquier valor salvo "0" apaga la GPU.
    return !(length == 1 && value[0] == L'0');
}

}  // namespace stp

#endif  // _WIN32
