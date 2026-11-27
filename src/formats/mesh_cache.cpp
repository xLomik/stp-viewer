// Cache en disco de mallas terminadas (ver mesh_cache.h).
//
// Una entrada es el archivo <id en hex>.mesh, todo little-endian (x86-64):
//   "STPVMESH"       firma, 8 bytes
//   bloque de clave  u32 version del formato, marca de compilacion, u64 hash
//                    del contenido, u64 longitud, extension, u64 bits de la calidad
//   carga            Mesh y LoadStats campo a campo (encodePayload)
//   u64 suma         hashBytes de todo lo anterior
// Cadenas: u32 longitud + bytes. Vectores: u64 cantidad + elementos.
// Posiciones y puntos de aristas van en double porque las medidas tienen que
// salir identicas; las normales en float, que solo sirven para sombrear.
#include "mesh_cache.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shlobj.h>
#else
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace stp {
namespace {

constexpr char kMagic[8] = {'S', 'T', 'P', 'V', 'M', 'E', 'S', 'H'};
// Subirla cada vez que cambie lo que se guarda o como.
constexpr std::uint32_t kFormatVersion = 1;
// build.sh y build.bat pasan una marca comun a todos los binarios de una
// compilacion, para que el visor y la DLL de miniaturas compartan entradas.
#ifdef STP_BUILD_STAMP
constexpr char kBuildStamp[] = STP_BUILD_STAMP;
#else
constexpr char kBuildStamp[] = __DATE__ " " __TIME__;
#endif
constexpr std::uint64_t kKeySeed = 0x6b65792d6d657368ull;
constexpr std::uint64_t kSumSeed = 0x73756d2d6d657368ull;
// Temporales de un proceso que murio a mitad de escritura.
constexpr auto kStaleTemp = std::chrono::minutes(10);

static_assert(sizeof(Vec3) == 3 * sizeof(double) && std::is_trivially_copyable<Vec3>::value,
              "Vec3 se copia en bloque");

struct Config {
    std::mutex mutex;
    fs::path dir;
    MeshCacheLimits limits;
};

Config& config() {
    static Config instance;
    return instance;
}

void snapshot(fs::path* dir, MeshCacheLimits* limits) {
    Config& c = config();
    std::lock_guard<std::mutex> lock(c.mutex);
    if (dir) *dir = c.dir;
    if (limits) *limits = c.limits;
}

std::atomic<std::uint64_t> g_hits{0};
std::atomic<std::uint64_t> g_misses{0};
std::atomic<std::uint64_t> g_writes{0};
std::atomic<std::uint64_t> g_rejected{0};
std::atomic<std::uint64_t> g_evicted{0};
std::atomic<std::uint32_t> g_tempCounter{0};

// --- hash -----------------------------------------------------------------------

constexpr std::uint64_t kP1 = 0x9E3779B185EBCA87ull;
constexpr std::uint64_t kP2 = 0xC2B2AE3D27D4EB4Full;
constexpr std::uint64_t kP3 = 0x165667B19E3779F9ull;
constexpr std::uint64_t kP4 = 0x85EBCA77C2B2AE63ull;
constexpr std::uint64_t kP5 = 0x27D4EB2F165667C5ull;

inline std::uint64_t rotl(std::uint64_t x, int r) { return (x << r) | (x >> (64 - r)); }

inline std::uint64_t read64(const unsigned char* p) {
    std::uint64_t v;
    std::memcpy(&v, p, 8);
    return v;
}

inline std::uint64_t mixRound(std::uint64_t acc, std::uint64_t input) {
    acc += input * kP2;
    acc = rotl(acc, 31);
    return acc * kP1;
}

inline std::uint64_t mergeRound(std::uint64_t acc, std::uint64_t lane) {
    acc ^= mixRound(0, lane);
    return acc * kP1 + kP4;
}

// --- codificacion -----------------------------------------------------------------

class Encoder {
public:
    std::string out;

    void raw(const void* data, std::size_t n) {
        if (n) out.append(static_cast<const char*>(data), n);
    }
    void u8(std::uint8_t v) { raw(&v, 1); }
    void u32(std::uint32_t v) { raw(&v, 4); }
    void i32(std::int32_t v) { raw(&v, 4); }
    void u64(std::uint64_t v) { raw(&v, 8); }
    void f64(double v) { raw(&v, 8); }
    void vec(const Vec3& v) { raw(&v, sizeof v); }
    void str(const std::string& s) {
        u32(static_cast<std::uint32_t>(s.size()));
        raw(s.data(), s.size());
    }
    template <class T>
    void pod(const std::vector<T>& v) {
        static_assert(std::is_trivially_copyable<T>::value, "solo tipos planos");
        u64(v.size());
        raw(v.data(), v.size() * sizeof(T));
    }
};

// Lee sin salirse nunca del bloque: al primer error queda en falla y todo lo
// que sigue devuelve ceros, asi el que llama solo revisa al final.
class Decoder {
public:
    Decoder(const char* data, std::size_t length) : m_p(data), m_end(data + length) {}

    bool ok() const { return m_ok; }
    bool atEnd() const { return m_ok && m_p == m_end; }
    std::size_t left() const { return static_cast<std::size_t>(m_end - m_p); }
    void fail() {
        m_ok = false;
        m_p = m_end;
    }

    void raw(void* dst, std::size_t n) {
        if (!m_ok || n > left()) {
            fail();
            return;
        }
        if (n) std::memcpy(dst, m_p, n);
        m_p += n;
    }
    std::uint8_t u8() {
        std::uint8_t v = 0;
        raw(&v, 1);
        return v;
    }
    std::uint32_t u32() {
        std::uint32_t v = 0;
        raw(&v, 4);
        return v;
    }
    std::int32_t i32() {
        std::int32_t v = 0;
        raw(&v, 4);
        return v;
    }
    std::uint64_t u64() {
        std::uint64_t v = 0;
        raw(&v, 8);
        return v;
    }
    double f64() {
        double v = 0;
        raw(&v, 8);
        return v;
    }
    Vec3 vec() {
        Vec3 v;
        raw(&v, sizeof v);
        return v;
    }
    void str(std::string* s) {
        const std::uint32_t n = u32();
        if (!m_ok || n > left()) {
            fail();
            return;
        }
        s->assign(m_p, n);
        m_p += n;
    }
    // Cantidad de elementos que ocupan al menos minBytes cada uno. Si no caben
    // en lo que queda del archivo es basura: asi un numero danado nunca pide
    // memoria sin limite.
    std::size_t count(std::size_t minBytes) {
        const std::uint64_t n = u64();
        if (!m_ok || n > left() / minBytes) {
            fail();
            return 0;
        }
        return static_cast<std::size_t>(n);
    }
    template <class T>
    void pod(std::vector<T>* v) {
        static_assert(std::is_trivially_copyable<T>::value, "solo tipos planos");
        const std::size_t n = count(sizeof(T));
        if (!m_ok) return;
        v->resize(n);
        raw(v->data(), n * sizeof(T));
    }

private:
    const char* m_p;
    const char* m_end;
    bool m_ok = true;
};

std::string keyBlock(const MeshCacheKey& key) {
    Encoder e;
    e.u32(kFormatVersion);
    e.str(kBuildStamp);
    e.u64(key.contentHash);
    e.u64(key.length);
    e.str(key.extension);
    std::uint64_t bits = 0;
    std::memcpy(&bits, &key.quality, sizeof bits);
    e.u64(bits);
    return std::move(e.out);
}

void encodePayload(Encoder& e, const Mesh& m, const LoadStats& s) {
    e.pod(m.positions);

    e.u64(m.normals.size());
    const std::size_t at = e.out.size();
    e.out.resize(at + m.normals.size() * 3 * sizeof(float));
    char* dst = &e.out[0] + at;
    for (const Vec3& n : m.normals) {
        const float f[3] = {static_cast<float>(n.x), static_cast<float>(n.y),
                            static_cast<float>(n.z)};
        std::memcpy(dst, f, sizeof f);
        dst += sizeof f;
    }

    e.pod(m.indices);
    e.pod(m.edgeLines);
    e.pod(m.edgeCurve);

    e.u64(m.texts.size());
    for (const MeshText& t : m.texts) {
        e.str(t.text);
        e.vec(t.position);
        e.vec(t.direction);
        e.vec(t.up);
        e.f64(t.height);
        e.f64(t.widthFactor);
        e.f64(t.fitWidth);
        e.i32(t.halign);
        e.i32(t.valign);
    }

    e.u64(m.features.circles.size());
    for (const CircleFeature& c : m.features.circles) {
        e.vec(c.center);
        e.vec(c.normal);
        e.vec(c.xAxis);
        e.f64(c.radius);
        e.f64(c.startAngle);
        e.f64(c.sweep);
    }
    e.u64(m.features.faces.size());
    for (const FaceFeature& f : m.features.faces) {
        e.u32(f.firstTriangle);
        e.u32(f.triangleCount);
        e.u32(static_cast<std::uint32_t>(f.kind));
        e.f64(f.radius);
        e.vec(f.axisOrigin);
        e.vec(f.axisDir);
    }
    e.u64(m.features.contours.size());
    for (const ContourFeature& c : m.features.contours) {
        e.pod(c.points);
        e.pod(c.bulges);
        e.vec(c.normal);
    }

    e.i32(static_cast<std::int32_t>(m.units));
    e.vec(m.bounds.lo);
    e.vec(m.bounds.hi);
    e.i32(m.faces);
    e.i32(m.facesFailed);
    e.i32(m.facesApproximated);
    e.i32(m.solids);

    e.str(s.schema);
    e.str(s.name);
    e.i32(s.solids);
    e.i32(s.faces);
    e.i32(s.facesFailed);
    e.i32(s.facesApproximated);
    e.u64(s.triangles);
    e.f64(s.deflection);
    e.u8(s.truncated ? 1 : 0);
}

// Tamanos minimos codificados de cada elemento, para acotar las cantidades.
constexpr std::size_t kTextMinBytes = 4 + 3 * 24 + 3 * 8 + 2 * 4;
constexpr std::size_t kCircleMinBytes = 3 * 24 + 3 * 8;
constexpr std::size_t kFaceMinBytes = 3 * 4 + 8 + 2 * 24;
constexpr std::size_t kContourMinBytes = 8 + 8 + 24;

void decodePayload(Decoder& d, Mesh* m, LoadStats* s) {
    d.pod(&m->positions);

    const std::size_t normals = d.count(3 * sizeof(float));
    if (!d.ok()) return;
    m->normals.resize(normals);
    for (Vec3& n : m->normals) {
        float f[3];
        d.raw(f, sizeof f);
        n = Vec3(f[0], f[1], f[2]);
    }

    d.pod(&m->indices);
    d.pod(&m->edgeLines);
    d.pod(&m->edgeCurve);

    const std::size_t texts = d.count(kTextMinBytes);
    if (!d.ok()) return;
    m->texts.resize(texts);
    for (MeshText& t : m->texts) {
        d.str(&t.text);
        t.position = d.vec();
        t.direction = d.vec();
        t.up = d.vec();
        t.height = d.f64();
        t.widthFactor = d.f64();
        t.fitWidth = d.f64();
        t.halign = d.i32();
        t.valign = d.i32();
    }

    const std::size_t circles = d.count(kCircleMinBytes);
    if (!d.ok()) return;
    m->features.circles.resize(circles);
    for (CircleFeature& c : m->features.circles) {
        c.center = d.vec();
        c.normal = d.vec();
        c.xAxis = d.vec();
        c.radius = d.f64();
        c.startAngle = d.f64();
        c.sweep = d.f64();
    }
    const std::size_t faces = d.count(kFaceMinBytes);
    if (!d.ok()) return;
    m->features.faces.resize(faces);
    for (FaceFeature& f : m->features.faces) {
        f.firstTriangle = d.u32();
        f.triangleCount = d.u32();
        const std::uint32_t kind = d.u32();
        if (kind > static_cast<std::uint32_t>(SurfaceKind::Other)) d.fail();
        f.kind = d.ok() ? static_cast<SurfaceKind>(kind) : SurfaceKind::Other;
        f.radius = d.f64();
        f.axisOrigin = d.vec();
        f.axisDir = d.vec();
    }
    const std::size_t contours = d.count(kContourMinBytes);
    if (!d.ok()) return;
    m->features.contours.resize(contours);
    for (ContourFeature& c : m->features.contours) {
        d.pod(&c.points);
        d.pod(&c.bulges);
        c.normal = d.vec();
        if (!d.ok()) return;
    }

    const std::int32_t units = d.i32();
    if (units < 0 || units > static_cast<std::int32_t>(LengthUnit::Foot)) d.fail();
    m->units = d.ok() ? static_cast<LengthUnit>(units) : LengthUnit::Unknown;
    m->bounds.lo = d.vec();
    m->bounds.hi = d.vec();
    m->faces = d.i32();
    m->facesFailed = d.i32();
    m->facesApproximated = d.i32();
    m->solids = d.i32();

    d.str(&s->schema);
    d.str(&s->name);
    s->solids = d.i32();
    s->faces = d.i32();
    s->facesFailed = d.i32();
    s->facesApproximated = d.i32();
    s->triangles = static_cast<std::size_t>(d.u64());
    s->deflection = d.f64();
    const std::uint8_t truncated = d.u8();
    if (truncated > 1) d.fail();
    s->truncated = truncated != 0;
}

// Lo que el resto del programa da por cierto de una malla: indices dentro de
// los vertices, una normal por vertice, una marca por segmento, caras dentro
// de los triangulos. Se exige al leer y tambien antes de escribir.
bool meshIsConsistent(const Mesh& m) {
    const std::size_t vertices = m.positions.size();
    if (vertices > 0xFFFFFFFFull || m.normals.size() != vertices) return false;
    if (m.indices.size() % 3 != 0) return false;
    for (const std::uint32_t index : m.indices) {
        if (index >= vertices) return false;
    }
    if (m.edgeLines.size() % 2 != 0 || m.edgeCurve.size() != m.edgeLines.size() / 2) return false;
    for (const std::uint8_t c : m.edgeCurve) {
        if (c > 1) return false;
    }
    const std::uint64_t triangles = m.indices.size() / 3;
    for (const FaceFeature& f : m.features.faces) {
        if (static_cast<std::uint64_t>(f.firstTriangle) + f.triangleCount > triangles) return false;
        if (f.kind < SurfaceKind::Plane || f.kind > SurfaceKind::Other) return false;
    }
    if (m.units < LengthUnit::Unknown || m.units > LengthUnit::Foot) return false;
    return true;
}

// --- archivos -------------------------------------------------------------------

enum class ReadResult { Ok, Missing, Unreadable, Invalid };

struct FileBytes {
    std::unique_ptr<char[]> data;
    std::size_t size = 0;
};

#ifdef _WIN32

ReadResult readWholeFile(const fs::path& path, std::uint64_t maxBytes, FileBytes* out) {
    // Se comparte todo, borrado incluido: un lector nunca impide que otro
    // proceso reemplace o recorte la entrada.
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
                              nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        const DWORD code = GetLastError();
        return code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND
                   ? ReadResult::Missing
                   : ReadResult::Unreadable;
    }
    ReadResult result = ReadResult::Ok;
    LARGE_INTEGER size;
    if (!GetFileSizeEx(file, &size) || size.QuadPart < 0) {
        result = ReadResult::Unreadable;
    } else if (static_cast<std::uint64_t>(size.QuadPart) > maxBytes) {
        result = ReadResult::Invalid;
    } else {
        out->size = static_cast<std::size_t>(size.QuadPart);
        out->data.reset(new char[out->size ? out->size : 1]);
        std::size_t done = 0;
        while (done < out->size) {
            const DWORD chunk = static_cast<DWORD>(
                std::min<std::size_t>(out->size - done, 16u * 1024 * 1024));
            DWORD got = 0;
            if (!ReadFile(file, out->data.get() + done, chunk, &got, nullptr) || got == 0) {
                result = ReadResult::Invalid;  // se acorto mientras se leia
                break;
            }
            done += got;
        }
    }
    CloseHandle(file);
    return result;
}

bool writeWholeFile(const fs::path& path, const std::string& bytes) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    bool ok = true;
    std::size_t done = 0;
    while (ok && done < bytes.size()) {
        const DWORD chunk =
            static_cast<DWORD>(std::min<std::size_t>(bytes.size() - done, 16u * 1024 * 1024));
        DWORD wrote = 0;
        ok = WriteFile(file, bytes.data() + done, chunk, &wrote, nullptr) && wrote == chunk;
        done += wrote;
    }
    if (!CloseHandle(file)) ok = false;
    return ok;
}

bool replaceFile(const fs::path& from, const fs::path& to) {
    return MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
}

void touchFile(const fs::path& path) {
    HANDLE file = CreateFileW(path.c_str(), FILE_WRITE_ATTRIBUTES,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    SetFileTime(file, nullptr, nullptr, &now);
    CloseHandle(file);
}

unsigned long processId() { return static_cast<unsigned long>(GetCurrentProcessId()); }

#else

ReadResult readWholeFile(const fs::path& path, std::uint64_t maxBytes, FileBytes* out) {
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (!file) return errno == ENOENT ? ReadResult::Missing : ReadResult::Unreadable;
    ReadResult result = ReadResult::Ok;
    long size = -1;
    if (std::fseek(file, 0, SEEK_END) == 0) size = std::ftell(file);
    if (size < 0 || std::fseek(file, 0, SEEK_SET) != 0) {
        result = ReadResult::Unreadable;
    } else if (static_cast<std::uint64_t>(size) > maxBytes) {
        result = ReadResult::Invalid;
    } else {
        out->size = static_cast<std::size_t>(size);
        out->data.reset(new char[out->size ? out->size : 1]);
        if (std::fread(out->data.get(), 1, out->size, file) != out->size) {
            result = ReadResult::Invalid;
        }
    }
    std::fclose(file);
    return result;
}

bool writeWholeFile(const fs::path& path, const std::string& bytes) {
    std::FILE* file = std::fopen(path.c_str(), "wbx");  // x: nunca pisar otro temporal
    if (!file) return false;
    bool ok = std::fwrite(bytes.data(), 1, bytes.size(), file) == bytes.size();
    if (std::fclose(file) != 0) ok = false;
    return ok;
}

bool replaceFile(const fs::path& from, const fs::path& to) {
    std::error_code ec;
    fs::rename(from, to, ec);  // rename(2): reemplaza de forma atomica
    return !ec;
}

void touchFile(const fs::path& path) {
    std::error_code ec;
    fs::last_write_time(path, fs::file_time_type::clock::now(), ec);
}

unsigned long processId() { return static_cast<unsigned long>(getpid()); }

#endif

std::string hex64(std::uint64_t v) {
    static const char digits[] = "0123456789abcdef";
    std::string s(16, '0');
    for (int i = 15; i >= 0; --i) {
        s[static_cast<std::size_t>(i)] = digits[v & 15];
        v >>= 4;
    }
    return s;
}

// Nombre unico por proceso, hilo y escritura: dos miniaturas del mismo
// archivo en paralelo nunca escriben el mismo temporal.
std::string tempSuffix() {
    const std::uint64_t thread = std::hash<std::thread::id>()(std::this_thread::get_id());
    return std::to_string(processId()) + "-" + hex64(thread).substr(8) + "-" +
           std::to_string(g_tempCounter.fetch_add(1));
}

// Una sola lectura de la carpeta por escritura. Si se pasa de los limites se
// borran las entradas con fecha mas vieja (un acierto renueva la fecha).
void trimDirectory(const fs::path& dir, const MeshCacheLimits& limits, const fs::path& keep) {
    struct Entry {
        fs::path path;
        std::uint64_t size;
        fs::file_time_type time;
    };
    std::vector<Entry> entries;
    std::uint64_t total = 0;
    const fs::file_time_type now = fs::file_time_type::clock::now();
    const fs::path meshExt(".mesh"), tempExt(".tmp");

    std::error_code ec;
    fs::directory_iterator it(dir, ec);
    fs::directory_iterator end;
    for (; !ec && it != end; it.increment(ec)) {
        std::error_code e2;
        if (!it->is_regular_file(e2) || e2) continue;
        const fs::path& path = it->path();
        const fs::path ext = path.extension();
        if (ext != meshExt && ext != tempExt) continue;
        const std::uint64_t size = it->file_size(e2);
        if (e2) continue;
        const fs::file_time_type time = it->last_write_time(e2);
        if (e2) continue;
        if (ext == tempExt) {
            if (now - time > kStaleTemp) fs::remove(path, e2);
            continue;
        }
        entries.push_back({path, size, time});
        total += size;
    }

    std::size_t files = entries.size();
    if (total <= limits.maxBytes && files <= limits.maxFiles) return;
    std::sort(entries.begin(), entries.end(),
              [](const Entry& a, const Entry& b) { return a.time < b.time; });
    for (const Entry& entry : entries) {
        if (total <= limits.maxBytes && files <= limits.maxFiles) break;
        if (entry.path == keep) continue;
        std::error_code e2;
        // Si otro proceso ya la borro tambien cuenta como liberada.
        if (fs::remove(entry.path, e2) || !e2) {
            total -= entry.size;
            --files;
            g_evicted.fetch_add(1);
        }
    }
}

}  // namespace

// --- configuracion ------------------------------------------------------------------

void setMeshCacheDir(const std::wstring& dir) {
    Config& c = config();
    std::lock_guard<std::mutex> lock(c.mutex);
    c.dir = fs::path(dir);
}

void setMeshCacheDir(const std::string& utf8Dir) {
    Config& c = config();
    std::lock_guard<std::mutex> lock(c.mutex);
    c.dir = fs::u8path(utf8Dir);
}

bool meshCacheEnabled() {
    Config& c = config();
    std::lock_guard<std::mutex> lock(c.mutex);
    return !c.dir.empty();
}

std::wstring defaultMeshCacheDir() {
#ifdef _WIN32
    if (GetEnvironmentVariableW(L"STPVIEWER_NOCACHE", nullptr, 0) > 0) return std::wstring();
    // FOLDERID_LocalAppData, escrito aqui para no depender de libuuid.
    static const GUID kLocalAppData = {
        0xF1B32785, 0x6FBA, 0x4FCF, {0x9D, 0x55, 0x7B, 0x8E, 0x7F, 0x15, 0x70, 0x91}};
    std::wstring base;
    PWSTR known = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(kLocalAppData, 0, nullptr, &known)) && known) base = known;
    if (known) CoTaskMemFree(known);
    if (base.empty()) {
        const DWORD needed = GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0);
        if (needed > 1) {
            std::wstring value(needed, L'\0');
            const DWORD got = GetEnvironmentVariableW(L"LOCALAPPDATA", &value[0], needed);
            if (got > 0 && got < needed) base.assign(value.c_str(), got);
        }
    }
    if (base.empty()) return std::wstring();
    if (base.back() != L'\\' && base.back() != L'/') base.push_back(L'\\');
    return base + L"stp-viewer\\cache";
#else
    return std::wstring();
#endif
}

void setMeshCacheLimits(const MeshCacheLimits& limits) {
    Config& c = config();
    std::lock_guard<std::mutex> lock(c.mutex);
    c.limits = limits;
}

MeshCacheLimits meshCacheLimits() {
    MeshCacheLimits limits;
    snapshot(nullptr, &limits);
    return limits;
}

MeshCacheCounters meshCacheStats() {
    MeshCacheCounters c;
    c.hits = g_hits.load();
    c.misses = g_misses.load();
    c.writes = g_writes.load();
    c.rejected = g_rejected.load();
    c.evicted = g_evicted.load();
    return c;
}

// --- clave ----------------------------------------------------------------------------

std::uint64_t hashBytes(const void* data, std::size_t length, std::uint64_t seed) {
    const unsigned char* p = static_cast<const unsigned char*>(data);
    const unsigned char* const end = p + length;
    std::uint64_t h;
    if (length >= 32) {
        // Cuatro carriles independientes: el procesador los avanza en paralelo.
        std::uint64_t v1 = seed + kP1 + kP2, v2 = seed + kP2, v3 = seed, v4 = seed - kP1;
        const unsigned char* const limit = end - 32;
        do {
            v1 = mixRound(v1, read64(p));
            v2 = mixRound(v2, read64(p + 8));
            v3 = mixRound(v3, read64(p + 16));
            v4 = mixRound(v4, read64(p + 24));
            p += 32;
        } while (p <= limit);
        h = rotl(v1, 1) + rotl(v2, 7) + rotl(v3, 12) + rotl(v4, 18);
        h = mergeRound(h, v1);
        h = mergeRound(h, v2);
        h = mergeRound(h, v3);
        h = mergeRound(h, v4);
    } else {
        h = seed + kP5;
    }
    h += static_cast<std::uint64_t>(length);
    for (; end - p >= 8; p += 8) {
        h ^= mixRound(0, read64(p));
        h = rotl(h, 27) * kP1 + kP4;
    }
    if (end - p >= 4) {
        std::uint32_t v;
        std::memcpy(&v, p, 4);
        h ^= static_cast<std::uint64_t>(v) * kP1;
        h = rotl(h, 23) * kP2 + kP3;
        p += 4;
    }
    for (; p < end; ++p) {
        h ^= static_cast<std::uint64_t>(*p) * kP5;
        h = rotl(h, 11) * kP1;
    }
    h ^= h >> 33;
    h *= kP2;
    h ^= h >> 29;
    h *= kP3;
    h ^= h >> 32;
    return h;
}

std::uint64_t MeshCacheKey::id() const {
    const std::string block = keyBlock(*this);
    return hashBytes(block.data(), block.size(), kKeySeed);
}

std::string MeshCacheKey::fileName() const { return hex64(id()) + ".mesh"; }

MeshCacheKey makeMeshCacheKey(const char* data, std::size_t length, const std::string& extension,
                              double quality) {
    MeshCacheKey key;
    key.contentHash = data ? hashBytes(data, length) : 0;
    key.length = length;
    key.extension = extension;
    key.quality = quality;
    return key;
}

// --- entradas ---------------------------------------------------------------------------

std::string encodeMeshCacheEntry(const MeshCacheKey& key, const Mesh& mesh,
                                 const LoadStats& stats) {
    Encoder e;
    e.out.reserve(4096 + mesh.positions.size() * (sizeof(Vec3) + 3 * sizeof(float)) +
                  mesh.indices.size() * sizeof(std::uint32_t) +
                  mesh.edgeLines.size() * sizeof(Vec3) + mesh.edgeCurve.size() +
                  mesh.features.faces.size() * kFaceMinBytes +
                  mesh.features.circles.size() * kCircleMinBytes);
    e.raw(kMagic, sizeof kMagic);
    const std::string block = keyBlock(key);
    e.raw(block.data(), block.size());
    encodePayload(e, mesh, stats);
    e.u64(hashBytes(e.out.data(), e.out.size(), kSumSeed));
    return std::move(e.out);
}

bool decodeMeshCacheEntry(const MeshCacheKey& key, const char* data, std::size_t length,
                          Mesh* mesh, LoadStats* stats, bool checkSum) {
    if (!data || !mesh) return false;
    try {
        const std::string block = keyBlock(key);
        const std::size_t header = sizeof kMagic + block.size();
        if (length < header + 8) return false;
        if (std::memcmp(data, kMagic, sizeof kMagic) != 0) return false;
        // La clave completa repetida: un choque en el nombre del archivo no
        // puede cargar la malla de otro modelo.
        if (std::memcmp(data + sizeof kMagic, block.data(), block.size()) != 0) return false;
        const std::size_t body = length - 8;
        if (checkSum) {
            std::uint64_t stored = 0;
            std::memcpy(&stored, data + body, 8);
            if (hashBytes(data, body, kSumSeed) != stored) return false;
        }
        Decoder d(data + header, body - header);
        Mesh m;
        LoadStats s;
        decodePayload(d, &m, &s);
        if (!d.atEnd() || !meshIsConsistent(m)) return false;
        *mesh = std::move(m);
        if (stats) *stats = std::move(s);
        return true;
    } catch (...) {
        return false;  // sin memoria para una entrada enorme: se vuelve a cargar
    }
}

bool readMeshCache(const MeshCacheKey& key, Mesh* mesh, LoadStats* stats) {
    fs::path dir;
    MeshCacheLimits limits;
    snapshot(&dir, &limits);
    if (dir.empty() || !mesh) return false;
    try {
        const fs::path path = dir / key.fileName();
        ReadResult result;
        {
            FileBytes bytes;
            result = readWholeFile(path, limits.maxBytes, &bytes);
            if (result == ReadResult::Ok &&
                decodeMeshCacheEntry(key, bytes.data.get(), bytes.size, mesh, stats)) {
                bytes.data.reset();
                touchFile(path);
                g_hits.fetch_add(1);
                return true;
            }
        }
        g_misses.fetch_add(1);
        if (result == ReadResult::Missing || result == ReadResult::Unreadable) return false;
        // Truncada, danada, de otra version o ajena: se borra para que la
        // proxima carga completa la reemplace.
        std::error_code ec;
        fs::remove(path, ec);
        g_rejected.fetch_add(1);
        return false;
    } catch (...) {
        g_misses.fetch_add(1);
        return false;
    }
}

bool writeMeshCache(const MeshCacheKey& key, const Mesh& mesh, const LoadStats& stats) {
    fs::path dir;
    MeshCacheLimits limits;
    snapshot(&dir, &limits);
    if (dir.empty() || !meshIsConsistent(mesh)) return false;
    fs::path temp;
    try {
        const std::string bytes = encodeMeshCacheEntry(key, mesh, stats);
        // Una sola entrada no puede comerse la cache entera.
        if (bytes.size() > limits.maxBytes / 4) return false;
        std::error_code ec;
        fs::create_directories(dir, ec);
        const std::string name = key.fileName();
        const fs::path target = dir / name;
        temp = dir / (name + "." + tempSuffix() + ".tmp");
        if (!writeWholeFile(temp, bytes) || !replaceFile(temp, target)) {
            fs::remove(temp, ec);
            return false;
        }
        g_writes.fetch_add(1);
        trimDirectory(dir, limits, target);
        return true;
    } catch (...) {
        std::error_code ec;
        if (!temp.empty()) fs::remove(temp, ec);
        return false;
    }
}

}  // namespace stp
