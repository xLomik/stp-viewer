// Cache en disco de mallas terminadas: abrir otra vez el mismo modelo no
// vuelve a interpretar ni a mallar el archivo. La clave sale del contenido y
// no de la ruta, asi que un archivo copiado o renombrado sigue acertando y uno
// que cambio, aunque conserve el nombre, no.
//
// Es segura entre procesos (visor, panel de vista previa y miniaturas en
// dllhost a la vez): cada entrada se escribe en un temporal y se renombra
// encima, y quien lee valida todo antes de usarlo.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "../engine/mesh.h"
#include "../engine/step_model.h"

namespace stp {

// Carpeta de la cache. Vacia = cache apagada, que es el estado inicial.
void setMeshCacheDir(const std::wstring& dir);
void setMeshCacheDir(const std::string& utf8Dir);
bool meshCacheEnabled();

// %LOCALAPPDATA%\stp-viewer\cache en Windows. Vacia en otros sistemas y
// tambien si existe la variable de entorno STPVIEWER_NOCACHE: es la forma de
// apagar la cache sin tocar ajustes.
std::wstring defaultMeshCacheDir();

struct MeshCacheLimits {
    std::uint64_t maxBytes = 1024ull * 1024 * 1024;  // tamano total de la carpeta
    std::size_t maxFiles = 400;
    // Cargas mas rapidas que esto no merecen un archivo: releer el modelo
    // cuesta casi lo mismo que leer la cache.
    double minCostlyLoadMs = 100.0;  // STEP e IGES
    double minOtherLoadMs = 150.0;   // DXF, STL, OBJ, PLY
};
void setMeshCacheLimits(const MeshCacheLimits& limits);
MeshCacheLimits meshCacheLimits();

// Hash de 64 bits estilo xxh64: 8 bytes por paso en cuatro carriles, unos
// pocos ms para 32 MB.
std::uint64_t hashBytes(const void* data, std::size_t length, std::uint64_t seed = 0);

// Lo que identifica una entrada. id() mezcla tambien la version del formato y
// la marca de compilacion: cada compilacion nueva ignora las entradas viejas.
struct MeshCacheKey {
    std::uint64_t contentHash = 0;
    std::uint64_t length = 0;
    std::string extension;
    double quality = 0.0;  // se compara bit a bit

    std::uint64_t id() const;
    std::string fileName() const;  // "0123456789abcdef.mesh"
};

MeshCacheKey makeMeshCacheKey(const char* data, std::size_t length, const std::string& extension,
                              double quality);

// Busca la entrada en la carpeta configurada. Si esta danada, truncada o es
// de otra version la borra y devuelve false; mesh y stats solo se tocan si
// la lectura sale bien. Un acierto renueva la fecha del archivo (LRU).
bool readMeshCache(const MeshCacheKey& key, Mesh* mesh, LoadStats* stats);

// Guarda la entrada (temporal + renombrar) y despues recorta la carpeta a
// los limites borrando lo usado hace mas tiempo. Falla en silencio.
bool writeMeshCache(const MeshCacheKey& key, const Mesh& mesh, const LoadStats& stats);

// La entrada completa en memoria (firma, clave, carga y suma final). Lo usan
// las funciones de arriba y las pruebas, que con checkSum = false ejercitan
// las validaciones de la carga sobre bytes danados a proposito.
std::string encodeMeshCacheEntry(const MeshCacheKey& key, const Mesh& mesh,
                                 const LoadStats& stats);
bool decodeMeshCacheEntry(const MeshCacheKey& key, const char* data, std::size_t length,
                          Mesh* mesh, LoadStats* stats, bool checkSum = true);

// Contadores del proceso, por consulta (una miniatura puede consultar dos claves).
struct MeshCacheCounters {
    std::uint64_t hits = 0;
    std::uint64_t misses = 0;
    std::uint64_t writes = 0;
    std::uint64_t rejected = 0;  // entradas invalidas que se borraron
    std::uint64_t evicted = 0;   // borradas para respetar los limites
};
MeshCacheCounters meshCacheStats();

}  // namespace stp
