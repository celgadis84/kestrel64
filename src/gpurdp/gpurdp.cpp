// kestrel64 -- GPU-RDP propio, fases 0 y 1 (ver gpurdp.hpp y docs/GPU-RDP.md).
//
// Vulkan a pelo sobre volk (el mismo cargador que usa el presentador): una instancia, un
// dispositivo con una cola grafica+compute que el presentador comparte, buffers (espejo de la
// RDRAM y de sus bits ocultos, registros, TMEM, resultados) y un pipeline de compute por
// primitiva. Nada de Granite: todo lo que hay aqui es codigo propio.
//
// Fase 5: KESTREL_GPURDP_LOCAL=1 da a cada buffer un gemelo en memoria de la GPU (DEVICE_LOCAL),
// que es el que lee y escribe el shader; el visible desde el anfitrion queda de intermediario
// con los mismos desplazamientos, y por vaciado se copian por DMA solo las zonas que hacen
// falta. Medido (RX 570, SM64): las copias cuestan mas que leer por PCIe lo poco que toca cada
// vaciado (32,7 s contra 28,9 s), asi que de fabrica el shader usa la memoria del anfitrion.
#include "gpurdp.hpp"
#include "../rdp/texpack.hpp"

// Las estructuras de Vulkan se inicializan como {sType} y el resto a cero: es lo idiomatico,
// no un olvido.
#pragma clang diagnostic ignored "-Wmissing-field-initializers"

#define VK_NO_PROTOTYPES
#include <volk.h>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/stat.h>
#endif
#include <string>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <utility>
#include <vector>
#include <map>
#include <tuple>

// Tabla del divisor del blender (third_party/rdp-luts, medida en hardware; la misma que usa SoftRDP).
#include "../../third_party/rdp-luts/luts.hpp"

namespace kestrel::gpurdp {

#include "gpurdp_spv.inc"

namespace {

struct Push {
  u32 addr, width, bpp, x0, y0, x1, y1, color, base, count, pass;
  u32 sh;   // fase 6: log2 del escalado de la pasada (0 = 1x)
};

struct Buf {
  VkBuffer buf = VK_NULL_HANDLE;
  VkDeviceMemory mem = VK_NULL_HANDLE;
  u8* map = nullptr;
  VkDeviceSize size = 0;
  bool coherent = true;
  // Gemelo en memoria de la GPU (el que ve el shader); nulo = el shader usa buf directamente.
  VkBuffer dbuf = VK_NULL_HANDLE;
  VkDeviceMemory dmem = VK_NULL_HANDLE;
  auto shaderBuf() const -> VkBuffer { return dbuf ? dbuf : buf; }
};

// Triangulos por vaciado como mucho (tamano fijo de los buffers de registros y resultados).
constexpr u32 kMaxTri = 4096;

// Instantaneas de TMEM por vaciado como mucho: 4 KB de TMEM (con la paleta) cada una.
constexpr u32 kMaxTmem = 512, kTmemBytes = 0x1000;

// Cola unificada: rellenos y triangulos en el orden del FIFO.
struct Op { bool tri; u32 idx; };

struct Ctx {
  VkInstance inst = VK_NULL_HANDLE;
  VkPhysicalDevice phys = VK_NULL_HANDLE;
  VkDevice dev = VK_NULL_HANDLE;
  u32 qfamily = 0;
  VkQueue queue = VK_NULL_HANDLE;
  VkCommandPool pool = VK_NULL_HANDLE;
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  VkFence fence = VK_NULL_HANDLE;
  Buf ram, hid, recs, lut, outs, tmem;
  VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
  VkPipelineLayout pl = VK_NULL_HANDLE;
  VkPipeline fill = VK_NULL_HANDLE, tri = VK_NULL_HANDLE;
  // Fase 6: texturas HD. tri_hd = tri.comp con HD (doubles); `hd` = cabeceras y niveles de las
  // texturas subidas, por (Tex*, escala S, escala T), asignadas en orden y vaciadas enteras
  // cuando no caben y la cola esta vacia (o cuando texpack se reinicia).
  VkPipeline triHd = VK_NULL_HANDLE;
  VkPipelineCache pcache = VK_NULL_HANDLE;   // persisted to disk, see pipeCachePath()
  bool f64 = false, hdFail = false;
  Buf hd;
  u32 hdUsed = 0, hdEpoch = 0;
  bool hdDirty = false;
  std::map<std::tuple<const void*, u64, u64>, u32> hdMap;
  VkDescriptorPool dpool = VK_NULL_HANDLE;
  VkDescriptorSet set = VK_NULL_HANDLE;
  // Fase 6: copia de alta resolucion (S = 1 << up) de la RDRAM y de sus bits ocultos, y el set
  // que la pone en los enlaces 0/1 (el resto, los mismos).
  u32 up = 0, baseUp = 0, hiShift = 0;   // en uso, el de arranque, el de hram/hhid
  VkDeviceSize maxRange = ~VkDeviceSize(0);  // maxStorageBufferRange (x8 = 512 MB de hram)
  Buf hram, hhid;
  VkDescriptorSet setHi = VK_NULL_HANDLE;
  std::vector<FillRect> q;
  std::vector<TriRec> tris;
  std::vector<u8> tslots;    // instantaneas de TMEM del lote, kTmemBytes cada una
  std::vector<Op> ops;
  u64 nFill = 0, nTri = 0, nFlush = 0, nTex = 0, nSlot = 0;
  // Tiempo de anfitrion de los vaciados (ns): preparar y subir, grabar, enviar+esperar, bajar.
  u64 tUp = 0, tRec = 0, tWait = 0, tDown = 0;
  u64 nBar = 0, nOps = 0, nDisp = 0;   // barreras entre unidades, primitivas, despachos de tramo
  bool local = false;   // gemelos en memoria de la GPU en uso
  // KESTREL_GPURDP_GPUTIME=1: marcas de tiempo de la GPU por vaciado (subida, despachos, bajada)
  // para separar trabajo de GPU de la ida y vuelta del envio. Solo medida.
  VkQueryPool qpool = VK_NULL_HANDLE;
  double tsPeriod = 0;   // ns por tic
  u64 gUp = 0, gRun = 0, gDown = 0;   // ns de GPU
  SharedVk shared{};
  // Modo sombra (con escalado): el CPU pinta la RDRAM a 1x y la GPU solo la copia de alta, sin
  // esperar ni devolver nada. inflight = lote enviado cuyo fence aun no se ha esperado.
  bool inflight = false;
  // Pixel que escribio otro (CPU, DMA, una primitiva que no paso por la cola): se replica en su
  // bloque SxS de la copia de alta antes del lote. hid = bits ocultos (solo 16 bpp).
  struct Patch { u32 a; u8 bpp, hasHid, hid; u8 v[4]; };
  std::vector<Patch> patches;
  // Caja de pixeles [x0,x1) x [y0,y1) de una imagen (base, paso de fila en bytes, bpp).
  struct Rect { u32 base, row, bpp, x0, x1, y0, y1; };
  std::vector<Rect> last;   // las de la ultima primitiva encolada: aun no pasadas al espejo
};

Ctx* g = nullptr;
std::atomic<bool> g_live{false};
constexpr u32 kBind = 7;       // enlaces del set: ram, hid, registros, blender, resultados, TMEM, HD
std::atomic<int> g_upReq{-1};   // requestUpscale: desplazamiento pedido, lo aplica flush

auto pickMemory(VkPhysicalDevice pd, u32 typeBits, bool& coherent) -> int {
  VkPhysicalDeviceMemoryProperties mp;
  vkGetPhysicalDeviceMemoryProperties(pd, &mp);
  // Se lee de vuelta cada flush: mejor memoria cacheada en el anfitrion. Coherente si se puede,
  // si no se invalida a mano antes de leer.
  const VkMemoryPropertyFlags want[] = {
    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
  };
  for(auto f : want)
    for(u32 i = 0; i < mp.memoryTypeCount; i++)
      if((typeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & f) == f) {
        coherent = (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
        return (int)i;
      }
  return -1;
}

// Memoria solo de la GPU para el gemelo; -1 si no hay.
auto pickLocal(VkPhysicalDevice pd, u32 typeBits) -> int {
  VkPhysicalDeviceMemoryProperties mp;
  vkGetPhysicalDeviceMemoryProperties(pd, &mp);
  for(u32 i = 0; i < mp.memoryTypeCount; i++)
    if((typeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
      return (int)i;
  return -1;
}

auto makeLocal(Ctx& c, Buf& b) -> bool {
  VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  bi.size = b.size;
  bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  if(vkCreateBuffer(c.dev, &bi, nullptr, &b.dbuf) != VK_SUCCESS) { b.dbuf = VK_NULL_HANDLE; return false; }
  VkMemoryRequirements mr;
  vkGetBufferMemoryRequirements(c.dev, b.dbuf, &mr);
  int t = pickLocal(c.phys, mr.memoryTypeBits);
  VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = mr.size; ai.memoryTypeIndex = (u32)t;
  if(t < 0 || vkAllocateMemory(c.dev, &ai, nullptr, &b.dmem) != VK_SUCCESS
     || vkBindBufferMemory(c.dev, b.dbuf, b.dmem, 0) != VK_SUCCESS) {
    vkDestroyBuffer(c.dev, b.dbuf, nullptr); b.dbuf = VK_NULL_HANDLE;
    if(b.dmem) { vkFreeMemory(c.dev, b.dmem, nullptr); b.dmem = VK_NULL_HANDLE; }
    return false;
  }
  return true;
}

// Factor de escalado pedido (2/4/8; otro valor, el inmediato inferior) -> log2.
auto upShift(int f) -> u32 { return f >= 8 ? 3u : f >= 4 ? 2u : f >= 2 ? 1u : 0u; }

auto makeBuf(Ctx& c, Buf& b, VkDeviceSize size) -> bool {
  b.size = (size + 3) & ~VkDeviceSize(3);
  if(b.size > c.maxRange) return false;   // el shader no podria direccionarlo entero
  VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  bi.size = b.size;
  bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  if(vkCreateBuffer(c.dev, &bi, nullptr, &b.buf) != VK_SUCCESS) return false;
  VkMemoryRequirements mr;
  vkGetBufferMemoryRequirements(c.dev, b.buf, &mr);
  int t = pickMemory(c.phys, mr.memoryTypeBits, b.coherent);
  if(t < 0) return false;
  VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = mr.size; ai.memoryTypeIndex = (u32)t;
  if(vkAllocateMemory(c.dev, &ai, nullptr, &b.mem) != VK_SUCCESS) return false;
  if(vkBindBufferMemory(c.dev, b.buf, b.mem, 0) != VK_SUCCESS) return false;
  void* p = nullptr;
  if(vkMapMemory(c.dev, b.mem, 0, VK_WHOLE_SIZE, 0, &p) != VK_SUCCESS) return false;
  b.map = (u8*)p;
  std::memset(b.map, 0, (size_t)b.size);
  return true;
}

auto freeBuf(Ctx& c, Buf& b) -> void {
  if(b.map) vkUnmapMemory(c.dev, b.mem);
  if(b.buf) vkDestroyBuffer(c.dev, b.buf, nullptr);
  if(b.mem) vkFreeMemory(c.dev, b.mem, nullptr);
  if(b.dbuf) vkDestroyBuffer(c.dev, b.dbuf, nullptr);
  if(b.dmem) vkFreeMemory(c.dev, b.dmem, nullptr);
  b = Buf{};
}

auto hasExt(const std::vector<VkExtensionProperties>& v, const char* n) -> bool {
  for(auto& e : v) if(!std::strcmp(e.extensionName, n)) return true;
  return false;
}

// On-disk VkPipelineCache. The tri/tri_hd compute shaders are large, and some drivers (AMD
// RX 570 here) do not keep their own shader cache for them: every launch recompiled both
// from SPIR-V, ~60 s of one host core, and the window gave up waiting for GPU-RDP after 15 s
// (no picture at all). The driver validates the blob header (vendor, device, pipelineCacheUUID)
// and ignores a stale one, so a driver update or another GPU just recompiles once.
// KESTREL_GPURDP_PIPECACHE=<file> overrides the path; "0" disables it.
auto pipeCachePath() -> std::string {
  if(const char* e = std::getenv("KESTREL_GPURDP_PIPECACHE"); e && e[0]) {
    if(!std::strcmp(e, "0")) return {};
    return e;
  }
#ifdef _WIN32
  const char* base = std::getenv("LOCALAPPDATA");
  if(!base || !base[0]) return {};
  std::string dir = std::string(base) + "\\kestrel64";
  CreateDirectoryA(dir.c_str(), nullptr);
  return dir + "\\gpurdp-pipelines.bin";
#else
  const char* base = std::getenv("XDG_CACHE_HOME");
  std::string dir;
  if(base && base[0]) dir = base;
  else if(const char* h = std::getenv("HOME"); h && h[0]) dir = std::string(h) + "/.cache";
  else return {};
  dir += "/kestrel64";
  mkdir(dir.c_str(), 0755);
  return dir + "/gpurdp-pipelines.bin";
#endif
}

auto loadPipeCache(Ctx& c) -> void {
  std::vector<u8> blob;
  const std::string path = pipeCachePath();
  if(!path.empty()) {
    if(FILE* f = std::fopen(path.c_str(), "rb")) {
      std::fseek(f, 0, SEEK_END);
      long n = std::ftell(f);
      std::fseek(f, 0, SEEK_SET);
      if(n > 0 && n < (64l << 20)) {
        blob.resize((size_t)n);
        if(std::fread(blob.data(), 1, blob.size(), f) != blob.size()) blob.clear();
      }
      std::fclose(f);
    }
  }
  VkPipelineCacheCreateInfo ci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
  ci.initialDataSize = blob.size(); ci.pInitialData = blob.empty() ? nullptr : blob.data();
  if(vkCreatePipelineCache(c.dev, &ci, nullptr, &c.pcache) != VK_SUCCESS) {
    ci.initialDataSize = 0; ci.pInitialData = nullptr;      // corrupt blob: start empty
    if(vkCreatePipelineCache(c.dev, &ci, nullptr, &c.pcache) != VK_SUCCESS) c.pcache = VK_NULL_HANDLE;
  }
}

auto savePipeCache(Ctx& c) -> void {
  const std::string path = pipeCachePath();
  if(path.empty() || !c.pcache) return;
  size_t n = 0;
  if(vkGetPipelineCacheData(c.dev, c.pcache, &n, nullptr) != VK_SUCCESS || !n) return;
  std::vector<u8> blob(n);
  if(vkGetPipelineCacheData(c.dev, c.pcache, &n, blob.data()) != VK_SUCCESS) return;
  // Write-then-rename so a kill mid-write never leaves a truncated cache behind.
  const std::string tmp = path + ".tmp";
  FILE* f = std::fopen(tmp.c_str(), "wb");
  if(!f) return;
  const bool ok = std::fwrite(blob.data(), 1, n, f) == n;
  std::fclose(f);
  if(!ok) { std::remove(tmp.c_str()); return; }
#ifdef _WIN32
  MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
#else
  std::rename(tmp.c_str(), path.c_str());
#endif
}

auto initVk(Ctx& c, u32 rdramSize) -> bool {
  if(volkInitialize() != VK_SUCCESS) { std::fprintf(stderr, "[gpurdp] sin cargador Vulkan\n"); return false; }
  // Extensiones de superficie si las hay: el presentador comparte esta instancia y crea su
  // superficie sobre ella.
  u32 n = 0; vkEnumerateInstanceExtensionProperties(nullptr, &n, nullptr);
  std::vector<VkExtensionProperties> ie(n);
  vkEnumerateInstanceExtensionProperties(nullptr, &n, ie.data());
  std::vector<const char*> iext;
  for(const char* e : {"VK_KHR_surface",
#ifdef _WIN32
                       "VK_KHR_win32_surface"
#else
                       "VK_KHR_xcb_surface", "VK_KHR_xlib_surface", "VK_KHR_wayland_surface",
                       "VK_EXT_metal_surface", "VK_KHR_portability_enumeration"
#endif
                      })
    if(hasExt(ie, e)) iext.push_back(e);
  VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO};
  app.pApplicationName = "kestrel64-gpurdp"; app.apiVersion = VK_API_VERSION_1_1;
  VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  ici.pApplicationInfo = &app;
  ici.enabledExtensionCount = (u32)iext.size(); ici.ppEnabledExtensionNames = iext.data();
#ifndef _WIN32
  // MoltenVK (macOS) no es Vulkan completo: sin este permiso el cargador no lo ensena.
  if(hasExt(ie, "VK_KHR_portability_enumeration"))
    ici.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
#endif
  if(vkCreateInstance(&ici, nullptr, &c.inst) != VK_SUCCESS) {
    std::fprintf(stderr, "[gpurdp] vkCreateInstance fallo\n"); c.inst = VK_NULL_HANDLE; return false;
  }
  volkLoadInstance(c.inst);

  u32 np = 0; vkEnumeratePhysicalDevices(c.inst, &np, nullptr);
  if(!np) { std::fprintf(stderr, "[gpurdp] sin dispositivos Vulkan\n"); return false; }
  std::vector<VkPhysicalDevice> pds(np);
  vkEnumeratePhysicalDevices(c.inst, &np, pds.data());
  // Una cola grafica (el presentador la usa para presentar) que tambien haga compute. Se
  // prefiere GPU discreta, igual que el presentador cuando elige solo.
  int best = -1;
  for(auto pd : pds) {
    u32 nq = 0; vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, nullptr);
    std::vector<VkQueueFamilyProperties> qs(nq);
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qs.data());
    for(u32 i = 0; i < nq; i++) {
      const VkQueueFlags need = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
      if((qs[i].queueFlags & need) != need) continue;
      VkPhysicalDeviceProperties p; vkGetPhysicalDeviceProperties(pd, &p);
      int score = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 2 :
                  p.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU ? 0 : 1;
      if(score > best) { best = score; c.phys = pd; c.qfamily = i; }
      break;
    }
  }
  if(c.phys == VK_NULL_HANDLE) { std::fprintf(stderr, "[gpurdp] sin cola grafica+compute\n"); return false; }
  // Vulkan por software (lavapipe en Linux sin driver): SoftRDP es mas rapido. Solo a peticion.
  if(best == 0 && !std::getenv("KESTREL_GPURDP")) {
    std::fprintf(stderr, "[gpurdp] solo hay Vulkan por CPU: se usa SoftRDP (KESTREL_GPURDP=1 lo fuerza)\n");
    return false;
  }

  u32 nd = 0; vkEnumerateDeviceExtensionProperties(c.phys, nullptr, &nd, nullptr);
  std::vector<VkExtensionProperties> de(nd);
  vkEnumerateDeviceExtensionProperties(c.phys, nullptr, &nd, de.data());
  std::vector<const char*> dext;
  if(hasExt(de, "VK_KHR_swapchain")) dext.push_back("VK_KHR_swapchain");
  // Obligatoria en cuanto el dispositivo la anuncia (MoltenVK).
  if(hasExt(de, "VK_KHR_portability_subset")) dext.push_back("VK_KHR_portability_subset");
  float prio = 1.0f;
  VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
  qci.queueFamilyIndex = c.qfamily; qci.queueCount = 1; qci.pQueuePriorities = &prio;
  VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
  dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci;
  dci.enabledExtensionCount = (u32)dext.size(); dci.ppEnabledExtensionNames = dext.data();
  VkPhysicalDeviceFeatures have{}, en{};
  vkGetPhysicalDeviceFeatures(c.phys, &have);
  en.shaderFloat64 = have.shaderFloat64;   // tri_hd
  c.f64 = have.shaderFloat64 == VK_TRUE;
  dci.pEnabledFeatures = &en;
  if(vkCreateDevice(c.phys, &dci, nullptr, &c.dev) != VK_SUCCESS) {
    std::fprintf(stderr, "[gpurdp] vkCreateDevice fallo\n"); c.dev = VK_NULL_HANDLE; return false;
  }
  volkLoadDevice(c.dev);
  vkGetDeviceQueue(c.dev, c.qfamily, 0, &c.queue);

  VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT; pci.queueFamilyIndex = c.qfamily;
  if(vkCreateCommandPool(c.dev, &pci, nullptr, &c.pool) != VK_SUCCESS) return false;
  VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  cai.commandPool = c.pool; cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cai.commandBufferCount = 1;
  if(vkAllocateCommandBuffers(c.dev, &cai, &c.cmd) != VK_SUCCESS) return false;
  VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  if(vkCreateFence(c.dev, &fci, nullptr, &c.fence) != VK_SUCCESS) return false;

  if(!makeBuf(c, c.ram, rdramSize) || !makeBuf(c, c.hid, rdramSize / 2)
     || !makeBuf(c, c.recs, VkDeviceSize(kMaxTri) * T_SIZE * 4) || !makeBuf(c, c.lut, sizeof RDP::blender_lut)
     || !makeBuf(c, c.outs, VkDeviceSize(kMaxTri) * 8 * 4)
     || !makeBuf(c, c.tmem, VkDeviceSize(kMaxTmem) * kTmemBytes)) {
    std::fprintf(stderr, "[gpurdp] no hay memoria visible para el espejo de RDRAM\n"); return false;
  }
  std::memcpy(c.lut.map, RDP::blender_lut, sizeof RDP::blender_lut);
  if(!c.lut.coherent) {
    VkMappedMemoryRange mr = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
    mr.memory = c.lut.mem; mr.size = VK_WHOLE_SIZE;
    vkFlushMappedMemoryRanges(c.dev, 1, &mr);
  }
  // Buffer HD: una palabra hasta la primera textura HD (el enlace 6 tiene que apuntar a algo);
  // hdUpload lo agranda entonces a KESTREL_GPURDP_HDMB (64 MB por defecto).
  if(!makeBuf(c, c.hd, 4)) return false;
  c.hdEpoch = texpack::g_epoch;
  // Escalado: KESTREL_GPURDP_UPSCALE, o la opcion general KESTREL_UPSCALE (la del lanzador).
  // x8 son 512 + 256 MB de copias de alta; si no caben (memoria o rango del buffer) sigue a 1x.
  { VkPhysicalDeviceProperties pp; vkGetPhysicalDeviceProperties(c.phys, &pp);
    c.maxRange = pp.limits.maxStorageBufferRange; }
  const char* upE = std::getenv("KESTREL_GPURDP_UPSCALE");
  if(!upE || !upE[0]) upE = std::getenv("KESTREL_UPSCALE");
  if(const char* e = upE; e && e[0]) {
    const int f = std::atoi(e);
    const u32 up = upShift(f);
    if(up) {
      if(makeBuf(c, c.hram, VkDeviceSize(rdramSize) << (2 * up))
         && makeBuf(c, c.hhid, VkDeviceSize(rdramSize / 2) << (2 * up))) c.up = c.baseUp = c.hiShift = up;
      else {
        freeBuf(c, c.hram); freeBuf(c, c.hhid); c.hram = Buf{}; c.hhid = Buf{};
        std::fprintf(stderr, "[gpurdp] sin memoria para escalar x%d; sigue a 1x\n", f);
      }
    }
  }
  // Gemelos en memoria de la GPU; si falta alguno, todos fuera (camino viejo entero).
  const char* lm = std::getenv("KESTREL_GPURDP_LOCAL");
  if(lm && lm[0] && lm[0] != '0') {
    Buf* all[] = {&c.ram, &c.hid, &c.recs, &c.lut, &c.outs, &c.tmem};
    c.local = true;
    for(Buf* b : all) if(!makeLocal(c, *b)) { c.local = false; break; }
    if(!c.local) {
      for(Buf* b : all) {
        if(b->dbuf) vkDestroyBuffer(c.dev, b->dbuf, nullptr);
        if(b->dmem) vkFreeMemory(c.dev, b->dmem, nullptr);
        b->dbuf = VK_NULL_HANDLE; b->dmem = VK_NULL_HANDLE;
      }
    } else {
      // Contenido inicial: la tabla del blender y el espejo a cero, una vez.
      VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
      bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
      vkBeginCommandBuffer(c.cmd, &bi);
      VkBufferCopy cp = {0, 0, c.lut.size};
      vkCmdCopyBuffer(c.cmd, c.lut.buf, c.lut.dbuf, 1, &cp);
      for(Buf* b : all) if(b != &c.lut) vkCmdFillBuffer(c.cmd, b->dbuf, 0, VK_WHOLE_SIZE, 0);
      vkEndCommandBuffer(c.cmd);
      VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
      si.commandBufferCount = 1; si.pCommandBuffers = &c.cmd;
      // Misma cola que el lote normal: mismo candado (la comparte el presentador).
      queueLock();
      const VkResult sr = vkQueueSubmit(c.queue, 1, &si, c.fence);
      queueUnlock();
      if(sr != VK_SUCCESS) return false;
      const VkResult wr = vkWaitForFences(c.dev, 1, &c.fence, VK_TRUE, ~0ull);
      vkResetFences(c.dev, 1, &c.fence);
      if(wr != VK_SUCCESS) return false;
    }
  }

  // kBind (7): ram, hid, registros, tabla del blender, resultados, TMEM, HD
  VkDescriptorSetLayoutBinding b[kBind] = {};
  for(u32 i = 0; i < kBind; i++) {
    b[i].binding = i; b[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    b[i].descriptorCount = 1; b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  }
  VkDescriptorSetLayoutCreateInfo dli = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  dli.bindingCount = kBind; dli.pBindings = b;
  if(vkCreateDescriptorSetLayout(c.dev, &dli, nullptr, &c.dsl) != VK_SUCCESS) return false;
  VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
  VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  pli.setLayoutCount = 1; pli.pSetLayouts = &c.dsl;
  pli.pushConstantRangeCount = 1; pli.pPushConstantRanges = &pr;
  if(vkCreatePipelineLayout(c.dev, &pli, nullptr, &c.pl) != VK_SUCCESS) return false;

  auto makePipe = [&](const u32* code, size_t bytes, VkPipeline& out) -> bool {
    VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = bytes; mi.pCode = code;
    VkShaderModule mod = VK_NULL_HANDLE;
    if(vkCreateShaderModule(c.dev, &mi, nullptr, &mod) != VK_SUCCESS) return false;
    VkComputePipelineCreateInfo cpi = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpi.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT; cpi.stage.module = mod; cpi.stage.pName = "main";
    cpi.layout = c.pl;
    VkResult r = vkCreateComputePipelines(c.dev, c.pcache, 1, &cpi, nullptr, &out);
    vkDestroyShaderModule(c.dev, mod, nullptr);
    return r == VK_SUCCESS;
  };
  loadPipeCache(c);
  const auto tp0 = std::chrono::steady_clock::now();
  if(!makePipe(kSpv_fill, sizeof kSpv_fill, c.fill) || !makePipe(kSpv_tri, sizeof kSpv_tri, c.tri)) return false;
  const auto tp1 = std::chrono::steady_clock::now();
  if(c.f64 && !makePipe(kSpv_tri_hd, sizeof kSpv_tri_hd, c.triHd)) c.triHd = VK_NULL_HANDLE;
  const auto tp2 = std::chrono::steady_clock::now();
  const double msBase = std::chrono::duration<double, std::milli>(tp1 - tp0).count();
  const double msHd   = std::chrono::duration<double, std::milli>(tp2 - tp1).count();
  // Rewrite the file when something was actually compiled (a cache hit is a few ms) or when
  // there is no file yet: the driver's own cache may have served this run but can be wiped
  // (Windows disk cleanup clears it), and then the next launch pays the full compile again.
  bool haveFile = false;
  if(const std::string p = pipeCachePath(); !p.empty())
    if(FILE* f = std::fopen(p.c_str(), "rb")) { haveFile = true; std::fclose(f); }
  if(msBase + msHd > 250.0 || !haveFile) savePipeCache(c);
  std::fprintf(stderr, "[gpurdp] pipelines ms: fill+tri=%.0f tri_hd=%.0f\n", msBase, msHd);

  VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kBind * 2};
  VkDescriptorPoolCreateInfo dpi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  dpi.maxSets = 2; dpi.poolSizeCount = 1; dpi.pPoolSizes = &ps;
  if(vkCreateDescriptorPool(c.dev, &dpi, nullptr, &c.dpool) != VK_SUCCESS) return false;
  VkDescriptorSetAllocateInfo dai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  dai.descriptorPool = c.dpool; dai.descriptorSetCount = 1; dai.pSetLayouts = &c.dsl;
  if(vkAllocateDescriptorSets(c.dev, &dai, &c.set) != VK_SUCCESS) return false;
  VkDescriptorBufferInfo bufs[kBind] = {{c.ram.shaderBuf(), 0, VK_WHOLE_SIZE}, {c.hid.shaderBuf(), 0, VK_WHOLE_SIZE},
                                         {c.recs.shaderBuf(), 0, VK_WHOLE_SIZE}, {c.lut.shaderBuf(), 0, VK_WHOLE_SIZE},
                                         {c.outs.shaderBuf(), 0, VK_WHOLE_SIZE}, {c.tmem.shaderBuf(), 0, VK_WHOLE_SIZE},
                                         {c.hd.buf, 0, VK_WHOLE_SIZE}};
  VkWriteDescriptorSet wr[kBind] = {};
  for(u32 i = 0; i < kBind; i++) {
    wr[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; wr[i].dstSet = c.set; wr[i].dstBinding = i;
    wr[i].descriptorCount = 1; wr[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    wr[i].pBufferInfo = &bufs[i];
  }
  vkUpdateDescriptorSets(c.dev, kBind, wr, 0, nullptr);
  if(c.up) {
    if(vkAllocateDescriptorSets(c.dev, &dai, &c.setHi) != VK_SUCCESS) return false;
    bufs[0] = {c.hram.buf, 0, VK_WHOLE_SIZE}; bufs[1] = {c.hhid.buf, 0, VK_WHOLE_SIZE};
    for(u32 i = 0; i < kBind; i++) wr[i].dstSet = c.setHi;
    vkUpdateDescriptorSets(c.dev, kBind, wr, 0, nullptr);
  }

  VkPhysicalDeviceProperties p; vkGetPhysicalDeviceProperties(c.phys, &p);
  if(const char* e = std::getenv("KESTREL_GPURDP_GPUTIME"); e && e[0] && e[0] != '0') {
    u32 nq = 0; vkGetPhysicalDeviceQueueFamilyProperties(c.phys, &nq, nullptr);
    std::vector<VkQueueFamilyProperties> qf(nq); vkGetPhysicalDeviceQueueFamilyProperties(c.phys, &nq, qf.data());
    if(c.qfamily < nq && qf[c.qfamily].timestampValidBits) {
      VkQueryPoolCreateInfo qi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
      qi.queryType = VK_QUERY_TYPE_TIMESTAMP; qi.queryCount = 4;
      if(vkCreateQueryPool(c.dev, &qi, nullptr, &c.qpool) == VK_SUCCESS) c.tsPeriod = p.limits.timestampPeriod;
    }
  }
  std::fprintf(stderr, "[gpurdp] gpu=\"%s\" cola=%u espejo=%u KB coherente=%d local=%d escala=%u hd=%u\n", p.deviceName,
               c.qfamily, (unsigned)(c.ram.size >> 10), (int)c.ram.coherent, (int)c.local, 1u << c.up,
               c.triHd ? 1u : 0u);
  return true;
}

auto destroy(Ctx& c) -> void {
  if(c.dev) {
    vkDeviceWaitIdle(c.dev);
    if(c.fill) vkDestroyPipeline(c.dev, c.fill, nullptr);
    if(c.tri) vkDestroyPipeline(c.dev, c.tri, nullptr);
    if(c.triHd) vkDestroyPipeline(c.dev, c.triHd, nullptr);
    if(c.pcache) vkDestroyPipelineCache(c.dev, c.pcache, nullptr);
    if(c.pl) vkDestroyPipelineLayout(c.dev, c.pl, nullptr);
    if(c.dpool) vkDestroyDescriptorPool(c.dev, c.dpool, nullptr);
    if(c.dsl) vkDestroyDescriptorSetLayout(c.dev, c.dsl, nullptr);
    freeBuf(c, c.ram); freeBuf(c, c.hid); freeBuf(c, c.recs); freeBuf(c, c.lut); freeBuf(c, c.outs); freeBuf(c, c.tmem);
    freeBuf(c, c.hram); freeBuf(c, c.hhid); freeBuf(c, c.hd);
    if(c.qpool) vkDestroyQueryPool(c.dev, c.qpool, nullptr);
    if(c.fence) vkDestroyFence(c.dev, c.fence, nullptr);
    if(c.pool) vkDestroyCommandPool(c.dev, c.pool, nullptr);
    vkDestroyDevice(c.dev, nullptr);
  }
  if(c.inst) vkDestroyInstance(c.inst, nullptr);
}

auto barrier(VkCommandBuffer cmd, VkAccessFlags dstAcc, VkPipelineStageFlags dstStage,
             VkAccessFlags srcAcc = VK_ACCESS_SHADER_WRITE_BIT,
             VkPipelineStageFlags srcStage = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT) -> void {
  VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  mb.srcAccessMask = srcAcc;
  mb.dstAccessMask = dstAcc;
  vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 1, &mb, 0, nullptr, 0, nullptr);
}

// Copias del espejo (mismo desplazamiento en origen y destino): ordena y funde los rangos que se
// tocan o se solapan. Un relleno de ancho completo pasa de una copia por fila a una sola, y
// vkCmdCopyBuffer no admite regiones solapadas en la misma orden.
auto mergeCopies(std::vector<VkBufferCopy>& v) -> void {
  if(v.size() < 2) return;
  std::sort(v.begin(), v.end(), [](const VkBufferCopy& a, const VkBufferCopy& b) { return a.srcOffset < b.srcOffset; });
  size_t o = 0;
  for(size_t i = 1; i < v.size(); i++) {
    VkBufferCopy& l = v[o];
    if(v[i].srcOffset <= l.srcOffset + l.size) {
      const VkDeviceSize e = std::max(l.srcOffset + l.size, v[i].srcOffset + v[i].size);
      l.size = e - l.srcOffset;
    } else v[++o] = v[i];
  }
  v.resize(o + 1);
}

// Huella de RDRAM de una primitiva: caja de pixeles sobre una imagen. Las columnas se ensanchan
// a grupos de 8 bytes alineados: una palabra del espejo (4 bytes) y una de bits ocultos (4
// medias palabras = 8 bytes de RDRAM) nunca quedan partidas entre dos huellas disjuntas, asi
// que dos primitivas con huellas disjuntas no tocan ni una palabra comun y conmutan.
struct Foot {
  u32 base, row, bpp, x0, x1, y0, y1;   // [x0,x1) x [y0,y1) en pixeles; row = bytes por fila
  u32 lo, hi;                           // [lo, hi) en bytes, alineado a 8
};

auto makeFoot(u32 base, u32 row, u32 bpp, u32 x0, u32 x1, u32 y0, u32 y1) -> Foot {
  Foot f = {base, row, bpp, x0, x1, y0, y1, 0, 0};
  f.lo = (base + y0 * row + x0 * bpp) & ~7u;
  f.hi = (base + (y1 - 1) * row + x1 * bpp + 7) & ~7u;
  return f;
}

auto footsMeet(const Foot& a, const Foot& b) -> bool {
  if(a.hi <= b.lo || b.hi <= a.lo) return false;
  // Misma imagen con filas a multiplo de 8: basta cruzar las cajas (columnas en grupos de 8).
  if(a.base == b.base && a.row == b.row && a.bpp == b.bpp && !(a.base & 7) && !(a.row & 7)) {
    if(a.y1 <= b.y0 || b.y1 <= a.y0) return false;
    const u32 ac0 = (a.x0 * a.bpp) & ~7u, ac1 = (a.x1 * a.bpp + 7) & ~7u;
    const u32 bc0 = (b.x0 * b.bpp) & ~7u, bc1 = (b.x1 * b.bpp + 7) & ~7u;
    return !(ac1 <= bc0 || bc1 <= ac0);
  }
  return true;   // otra imagen que se cruza en bytes: conservador
}

// Espera el lote del modo sombra en vuelo (antes de tocar lo que lee: registros, TMEM, la copia
// de alta, el command buffer o los sets).
auto waitIdle(Ctx& c) -> void {
  if(!c.inflight) return;
  c.inflight = false;
  const auto t0 = std::chrono::steady_clock::now();
  const VkResult r = vkWaitForFences(c.dev, 1, &c.fence, VK_TRUE, ~0ull);
  vkResetFences(c.dev, 1, &c.fence);
  c.tWait += (u64)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
  if(r != VK_SUCCESS) {
    static bool said = false;
    if(!said) { said = true; std::fprintf(stderr, "[gpurdp] espera del lote de alta fallo (%d)\n", (int)r); }
  }
}

// Memoria no coherente: lo escrito desde el anfitrion se hace visible a mano.
auto hostFlush(Ctx& c, Buf& b) -> void {
  if(b.coherent || !b.mem) return;
  VkMappedMemoryRange mr = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
  mr.memory = b.mem; mr.size = VK_WHOLE_SIZE;
  vkFlushMappedMemoryRanges(c.dev, 1, &mr);
}

// Graba en c.cmd los despachos de la cola, en orden y con barreras solo entre huellas que se
// cruzan. lo = pasada de 1x (la autoridad); con c.up, ademas la de alta de cada primitiva.
// Modo sombra (lo = false): solo la de alta; la RDRAM ya la pinto el CPU.
auto recordOps(Ctx& c, bool lo) -> void {
  vkCmdBindDescriptorSets(c.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, c.pl, 0, 1, &c.set, 0, nullptr);
  VkPipeline bound = VK_NULL_HANDLE;
  // Fase 5: barrera solo entre unidades cuyas huellas se cruzan (las disjuntas conmutan).
  // KESTREL_GPURDP_ALLBAR=1 vuelve a la barrera entre todas (A/B).
  static const bool allBar = [] { const char* e = std::getenv("KESTREL_GPURDP_ALLBAR"); return e && e[0] && e[0] != '0'; }();
  // Tramos: triangulos consecutivos con la misma color image y z image van en UN despacho por
  // teselas (tri.comp), que respeta el orden por pixel sin barreras. KESTREL_GPURDP_NOBATCH=1 =
  // un despacho por primitiva (A/B).
  static const bool noBatch = [] { const char* e = std::getenv("KESTREL_GPURDP_NOBATCH"); return e && e[0] && e[0] != '0'; }();
  std::vector<Foot> live;   // huellas desde la ultima barrera
  auto fence = [&](const Foot* f, int nf) {
    bool need = allBar || live.size() >= 64;
    for(int k = 0; k < nf && !need; k++)
      for(const Foot& l : live) if(footsMeet(f[k], l)) { need = true; break; }
    if(need && !live.empty()) {
      barrier(c.cmd, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
      live.clear();
      c.nBar++;
    }
    for(int k = 0; k < nf; k++) live.push_back(f[k]);
  };
  // Huellas de un triangulo (color, z): su caja de pixeles cubiertos. La zona subida son filas
  // enteras (lo que se sube y se baja), pero el shader solo lee y escribe dentro de la caja
  // (main() descarta todo pixel de fuera), asi que la caja es la huella exacta.
  auto triFeet = [&](const TriRec& t, Foot* f, int& nf) -> bool {
    const s32* w = t.w;
    const u32 bx = (u32)w[T_BX], by = (u32)w[T_BY], bw = (u32)w[T_BW], bh = (u32)w[T_BH];
    const u32 cbpp = w[T_CISZ] == 3 ? 4u : w[T_CISZ] == 1 ? 1u : 2u;
    const u32 ciw = (u32)w[T_CIW];
    nf = 0;
    if(!bw || !bh) return true;
    int n = 0;
    if(t.hi[0] > t.lo[0]) f[n++] = makeFoot((u32)w[T_CI], ciw * cbpp, cbpp, bx, bx + bw, by, by + bh);
    if(t.hi[1] > t.lo[1]) f[n++] = makeFoot((u32)w[T_ZI], ciw * 2, 2, bx, bx + bw, by, by + bh);
    nf = n;
    return true;
  };
  size_t i = 0;
  while(i < c.ops.size()) {
    const Op& op = c.ops[i];
    if(!op.tri) {
      const FillRect& r = c.q[op.idx];
      Foot f[1]; int nf = 0;
      if(r.x1 > r.x0 && r.y1 > r.y0) f[nf++] = makeFoot(r.addr, r.width * r.bpp, r.bpp, r.x0, r.x1, r.y0, r.y1);
      fence(f, nf);
      if(bound != c.fill) { vkCmdBindPipeline(c.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, c.fill); bound = c.fill; }
      // Rango de bytes del rectangulo (filas consecutivas): de su primer byte al ultimo.
      const u32 lo = r.addr + (r.y0 * r.width + r.x0) * r.bpp;
      const u32 hi = r.addr + ((r.y1 - 1) * r.width + r.x1) * r.bpp - 1;
      Push p = {r.addr, r.width, r.bpp, r.x0, r.y0, r.x1, r.y1, r.color, lo >> 2, (hi >> 2) - (lo >> 2) + 1, 0};
      // Por filas (fill.comp pass 2/3) cuando el paso de fila es multiplo de palabra: hilos solo
      // sobre el tramo [x0, x1) de cada fila y sin divisiones. Si no, un hilo por palabra del
      // rango lineal entero (pass 0/1). KESTREL_GPURDP_FILLLIN=1 fuerza el lineal (A/B).
      static const bool fillLin = [] { const char* e = std::getenv("KESTREL_GPURDP_FILLLIN"); return e && e[0] == '1'; }();
      const u32 rowsN = r.y1 - r.y0;
      const bool fillRows = !fillLin && rowsN > 0 && r.x1 > r.x0 && r.y1 > r.y0;
      if(lo) {
        if(fillRows && (r.width * r.bpp) % 4 == 0) {
          const u32 l0 = r.addr + (r.y0 * r.width + r.x0) * r.bpp, h0 = r.addr + (r.y0 * r.width + r.x1) * r.bpp - 1;
          p.base = l0 >> 2; p.count = (h0 >> 2) - p.base + 1; p.pass = 2;
          vkCmdPushConstants(c.cmd, c.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof p, &p);
          vkCmdDispatch(c.cmd, (p.count + 63) / 64, rowsN, 1);
        } else {
          vkCmdPushConstants(c.cmd, c.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof p, &p);
          vkCmdDispatch(c.cmd, (p.count + 63) / 64, 1, 1);
        }
        if(r.bpp == 2) {
          // Bits ocultos: entrada e = media palabra 2e; cuatro entradas por palabra del buffer.
          if(fillRows && r.width % 4 == 0) {
            const u32 e0 = (r.addr >> 1) + r.y0 * r.width + r.x0, e1 = (r.addr >> 1) + r.y0 * r.width + r.x1 - 1;
            p.base = e0 >> 2; p.count = (e1 >> 2) - p.base + 1; p.pass = 3;
            vkCmdPushConstants(c.cmd, c.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof p, &p);
            vkCmdDispatch(c.cmd, (p.count + 63) / 64, rowsN, 1);
          } else {
            p.base = (lo >> 1) >> 2; p.count = ((hi >> 1) >> 2) - p.base + 1; p.pass = 1;
            vkCmdPushConstants(c.cmd, c.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof p, &p);
            vkCmdDispatch(c.cmd, (p.count + 63) / 64, 1, 1);
          }
        }
      }
      if(c.up) {
        // Lo mismo en la copia de alta: el rango [lo, hi] de 1x es [lo*S^2, (hi+1)*S^2) alli.
        const u32 q2 = 2 * c.up;
        vkCmdBindDescriptorSets(c.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, c.pl, 0, 1, &c.setHi, 0, nullptr);
        p.sh = c.up; p.pass = 0;
        p.base = (lo << q2) >> 2; p.count = ((((hi + 1) << q2) - 1) >> 2) - p.base + 1;
        vkCmdPushConstants(c.cmd, c.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof p, &p);
        vkCmdDispatch(c.cmd, (p.count + 63) / 64, 1, 1);
        if(r.bpp == 2) {
          p.pass = 1;
          p.base = ((lo >> 1) << q2) >> 2; p.count = (((((hi >> 1) + 1) << q2) - 1) >> 2) - p.base + 1;
          vkCmdPushConstants(c.cmd, c.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof p, &p);
          vkCmdDispatch(c.cmd, (p.count + 63) / 64, 1, 1);
        }
        vkCmdBindDescriptorSets(c.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, c.pl, 0, 1, &c.set, 0, nullptr);
      }
      i++;
      continue;
    }
    // Tramo: desde este triangulo, mientras sigan triangulos con las mismas imagenes, huellas
    // exactas, y la union de color no se cruce con la union de z.
    const TriRec& t0 = c.tris[op.idx];
    Foot f[2]; int nf = 0;
    const bool exact0 = triFeet(t0, f, nf);
    const s32* w0 = t0.w;
    s32 ux0 = w0[T_BX], uy0 = w0[T_BY], ux1 = w0[T_BX] + w0[T_BW], uy1 = w0[T_BY] + w0[T_BH];
    bool hasC = t0.hi[0] > t0.lo[0], hasZ = t0.hi[1] > t0.lo[1];
    size_t j = i + 1;
    if(exact0 && !noBatch) {
      const u32 cbpp = w0[T_CISZ] == 3 ? 4u : w0[T_CISZ] == 1 ? 1u : 2u;
      const u32 ciw = (u32)w0[T_CIW];
      for(; j < c.ops.size(); j++) {
        const Op& o2 = c.ops[j];
        if(!o2.tri || o2.idx != c.ops[j - 1].idx + 1) break;
        const TriRec& t = c.tris[o2.idx];
        const s32* w = t.w;
        if(w[T_CI] != w0[T_CI] || w[T_CIW] != w0[T_CIW] || w[T_CISZ] != w0[T_CISZ] || w[T_ZI] != w0[T_ZI]) break;
        Foot g2[2]; int ng = 0;
        if(!triFeet(t, g2, ng)) break;
        const s32 nx0 = std::min(ux0, w[T_BX]), ny0 = std::min(uy0, w[T_BY]);
        const s32 nx1 = std::max(ux1, w[T_BX] + w[T_BW]), ny1 = std::max(uy1, w[T_BY] + w[T_BH]);
        const bool nc = hasC || t.hi[0] > t.lo[0], nz = hasZ || t.hi[1] > t.lo[1];
        if(nc && nz && nx1 > nx0 && ny1 > ny0) {
          const Foot cf = makeFoot((u32)w0[T_CI], ciw * cbpp, cbpp, nx0, nx1, ny0, ny1);
          const Foot zf = makeFoot((u32)w0[T_ZI], ciw * 2, 2, nx0, nx1, ny0, ny1);
          if(footsMeet(cf, zf)) break;
        }
        ux0 = nx0; uy0 = ny0; ux1 = nx1; uy1 = ny1; hasC = nc; hasZ = nz;
      }
      if(j - i > 1) {
        nf = 0;
        if(ux1 > ux0 && uy1 > uy0) {
          if(hasC) f[nf++] = makeFoot((u32)w0[T_CI], ciw * cbpp, cbpp, ux0, ux1, uy0, uy1);
          if(hasZ) f[nf++] = makeFoot((u32)w0[T_ZI], ciw * 2, 2, ux0, ux1, uy0, uy1);
        }
      }
    }
    fence(f, nf);
    VkPipeline want = c.tri;
    if(c.triHd)
      for(size_t k = i; k < j; k++) if(c.tris[c.ops[k].idx].w[T_HD]) { want = c.triHd; break; }
    if(bound != want) { vkCmdBindPipeline(c.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, want); bound = want; }
    Push p = {};
    p.addr = op.idx;                       // tri.comp: idx
    p.width = (u32)(j - i);                // tri.comp: count
    p.bpp = (u32)ux0; p.x0 = (u32)uy0;     // tri.comp: ux, uy
    p.y0 = (u32)std::max(0, ux1 - ux0); p.x1 = (u32)std::max(0, uy1 - uy0);   // tri.comp: uw, uh
    if(p.y0 && p.x1) {
      if(lo) {
        vkCmdPushConstants(c.cmd, c.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof p, &p);
        vkCmdDispatch(c.cmd, (p.y0 + 7) / 8, (p.x1 + 7) / 8, 1);
        c.nDisp++;
      }
      if(c.up) {
        // Pasada de alta: la union crecida un pixel de 1x por lado (tri.comp boxOf) y escalada.
        // Las huellas de alta son las de 1x en bloques, asi que las barreras de 1x valen.
        const s32 S = 1 << c.up;
        Push h = p;
        h.bpp = (u32)((ux0 - 1) * S); h.x0 = (u32)((uy0 - 1) * S);
        h.y0 = (u32)((ux1 - ux0 + 2) * S); h.x1 = (u32)((uy1 - uy0 + 2) * S);
        h.sh = c.up;
        vkCmdBindDescriptorSets(c.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, c.pl, 0, 1, &c.setHi, 0, nullptr);
        vkCmdPushConstants(c.cmd, c.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof h, &h);
        vkCmdDispatch(c.cmd, (h.y0 + 7) / 8, (h.x1 + 7) / 8, 1);
        vkCmdBindDescriptorSets(c.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, c.pl, 0, 1, &c.set, 0, nullptr);
      }
    }
    i = j;
  }
}

// Fase 6: lo que la RDRAM tiene distinto del espejo en las zonas que va a leer el lote lo
// escribio otro (CPU, DMA): ese pixel se replica en su bloque SxS de la copia de alta antes de
// pintar, para que el blender y la prueba de z de alta lean lo mismo que los de 1x. Lo que el
// RDP ya pinto coincide con el espejo y conserva su detalle.
auto resyncHi(Ctx& c, const u8* rdram, u32 size, const u8* hidden) -> void {
  struct Z { u32 bpp, base, lo, hi; };
  std::vector<Z> zs;
  for(const TriRec& t : c.tris) {
    const u32 cb = t.w[T_CISZ] == 3 ? 4u : t.w[T_CISZ] == 1 ? 1u : 2u;
    if(t.hi[0] > t.lo[0]) zs.push_back({cb, (u32)t.w[T_CI], t.lo[0], std::min(t.hi[0], size)});
    if(t.hi[1] > t.lo[1]) zs.push_back({2u, (u32)t.w[T_ZI], t.lo[1], std::min(t.hi[1], size)});
  }
  std::sort(zs.begin(), zs.end(), [](const Z& a, const Z& b) {
    return a.bpp != b.bpp ? a.bpp < b.bpp : a.base != b.base ? a.base < b.base : a.lo < b.lo; });
  const u32 q2 = 2 * c.up, nb = 1u << q2;
  size_t k = 0;
  while(k < zs.size()) {
    Z z = zs[k++];
    while(k < zs.size() && zs[k].bpp == z.bpp && zs[k].base == z.base && zs[k].lo <= z.hi) z.hi = std::max(z.hi, zs[k++].hi);
    const u32 bpp = z.bpp;
    u32 a = z.lo < z.base ? z.base : z.base + (z.lo - z.base) / bpp * bpp;
    const u32 hi = z.hi & ~1u;   // las zonas van a media palabra; el pixel entero o nada
    if(a >= hi) continue;
    const bool hidOk = hidden && bpp == 2;
    if(!std::memcmp(rdram + a, c.ram.map + a, hi - a)
       && (!hidOk || !std::memcmp(hidden + (a >> 1), c.hid.map + (a >> 1), (hi - a) >> 1))) continue;
    for(; a + bpp <= hi; a += bpp) {
      const bool dc = std::memcmp(rdram + a, c.ram.map + a, bpp) != 0;
      const bool dh = hidOk && hidden[a >> 1] != c.hid.map[a >> 1];
      if(!dc && !dh) continue;
      u8* d = c.hram.map + ((size_t)a << q2);
      for(u32 j = 0; j < nb; j++) std::memcpy(d + j * bpp, rdram + a, bpp);
      if(hidOk) std::memset(c.hhid.map + ((size_t)(a >> 1) << q2), hidden[a >> 1], nb);
    }
  }
}

// Cambio de escalado en caliente (al empezar un vaciado: la GPU esta parada). La copia de alta
// y su set se hacen a la medida la primera vez; al encender, el espejo de 1x va a cero para que
// resyncHi y scanoutHi den por vieja toda la copia de alta: se rehace desde la RDRAM al pintar
// encima y, mientras tanto, el barrido replica la fila de 1x.
auto applyUp(Ctx& c, u32 up) -> void {
  if(up == c.up) return;
  if(up && up != c.hiShift) {
    freeBuf(c, c.hram); freeBuf(c, c.hhid); c.hiShift = 0;
    if(!makeBuf(c, c.hram, c.ram.size << (2 * up)) || !makeBuf(c, c.hhid, c.hid.size << (2 * up))) {
      freeBuf(c, c.hram); freeBuf(c, c.hhid);
      std::fprintf(stderr, "[gpurdp] sin memoria para escalar x%u; sigue a x%u\n", 1u << up, 1u << c.up);
      c.up = 0;
      return;
    }
    c.hiShift = up;
    if(!c.setHi) {
      VkDescriptorSetAllocateInfo dai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
      dai.descriptorPool = c.dpool; dai.descriptorSetCount = 1; dai.pSetLayouts = &c.dsl;
      if(vkAllocateDescriptorSets(c.dev, &dai, &c.setHi) != VK_SUCCESS) {
        c.setHi = VK_NULL_HANDLE; c.up = 0;
        std::fprintf(stderr, "[gpurdp] sin set para escalar; sigue a 1x\n");
        return;
      }
    }
    VkDescriptorBufferInfo bufs[kBind] = {{c.hram.buf, 0, VK_WHOLE_SIZE}, {c.hhid.buf, 0, VK_WHOLE_SIZE},
                                           {c.recs.shaderBuf(), 0, VK_WHOLE_SIZE}, {c.lut.shaderBuf(), 0, VK_WHOLE_SIZE},
                                           {c.outs.shaderBuf(), 0, VK_WHOLE_SIZE}, {c.tmem.shaderBuf(), 0, VK_WHOLE_SIZE},
                                           {c.hd.buf, 0, VK_WHOLE_SIZE}};
    VkWriteDescriptorSet wr[kBind] = {};
    for(u32 i = 0; i < kBind; i++) {
      wr[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; wr[i].dstSet = c.setHi; wr[i].dstBinding = i;
      wr[i].descriptorCount = 1; wr[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
      wr[i].pBufferInfo = &bufs[i];
    }
    vkUpdateDescriptorSets(c.dev, kBind, wr, 0, nullptr);
  }
  if(up) { std::memset(c.ram.map, 0, (size_t)c.ram.size); std::memset(c.hid.map, 0, (size_t)c.hid.size); }
  std::fprintf(stderr, "[gpurdp] escalado interno x%u -> x%u\n", 1u << c.up, 1u << up);
  c.up = up;
}

}  // namespace

auto upscale() -> u32 { return active() ? 1u << g->up : 1u; }

auto requestUpscale(u32 factor) -> void {
  if(!active()) return;
  const int up = factor == 0 ? (int)g->baseUp : (int)upShift((int)factor);
  g_upReq.store(up, std::memory_order_release);
}

auto stats() -> Stats {
  Stats st;
  if(!active()) return st;
  const Ctx& c = *g;
  st.fills = c.nFill; st.tris = c.nTri; st.texTris = c.nTex; st.flushes = c.nFlush;
  st.prims = c.nOps; st.dispatches = c.nDisp;
  st.upNs = c.tUp; st.recNs = c.tRec; st.waitNs = c.tWait; st.downNs = c.tDown;
  return st;
}

auto scanoutHi(const u8* rdram, u32 size, u32 origin, u32 stride, u32 w, u32 h, u32 type,
               std::vector<u32>& out, u32& ow, u32& oh, u32 maxW, u32 maxH) -> bool {
  if(!active() || !g->up || (type != 2 && type != 3) || !w || !h) return false;
  const Ctx& c = *g;
  const u32 bpp = type == 3 ? 4u : 2u, S = 1u << c.up, q2 = 2 * c.up;
  // Factor de salida O <= S que quepa en el presentador (x8 de 640x480 no cabe): se toma una
  // de cada S/O submuestras del bloque, sin mezclar.
  u32 O = S;
  while(O > 1 && (w * O > maxW || h * O > maxH)) O >>= 1;
  const u32 step = S / O;
  ow = w * O; oh = h * O;
  out.assign((size_t)ow * oh, 0xff000000u);
  auto e5 = [](u32 v) -> u32 { return (v << 3) | (v >> 2); };
  auto rgba = [&](const u8* p) -> u32 {
    if(bpp == 4) return 0xff000000u | ((u32)p[2] << 16) | ((u32)p[1] << 8) | p[0];
    const u32 px = ((u32)p[0] << 8) | p[1];
    return 0xff000000u | (e5((px >> 1) & 31) << 16) | (e5((px >> 6) & 31) << 8) | e5(px >> 11);
  };
  for(u32 y = 0; y < h; y++) {
    const u32 row = origin + y * stride * bpp;
    if(row + w * bpp > size) break;
    // Fila que sigue siendo la del RDP: de la copia de alta; si no, la de 1x replicada.
    const bool hiOk = !std::memcmp(rdram + row, c.ram.map + row, w * bpp);
    for(u32 j = 0; j < O; j++) {
      u32* o = &out[(size_t)(y * O + j) * ow];
      for(u32 x = 0; x < w; x++) {
        const u32 a = row + x * bpp;
        if(hiOk) {
          const u8* p = c.hram.map + ((size_t)a << q2) + (size_t)j * step * S * bpp;
          for(u32 i = 0; i < O; i++) o[x * O + i] = rgba(p + i * step * bpp);
        } else {
          const u32 v = rgba(rdram + a);
          for(u32 i = 0; i < O; i++) o[x * O + i] = v;
        }
      }
    }
  }
  return true;
}

auto wanted() -> bool {
  // Rasterizador de fabrica; KESTREL_GPURDP=0 (lo que fijan las puertas) deja SoftRDP.
  const char* e = std::getenv("KESTREL_GPURDP");
  return !(e && e[0] == '0');
}

auto init(u32 rdramSize) -> bool {
  if(g || !wanted()) return g != nullptr;
  g = new Ctx();
  if(!initVk(*g, rdramSize)) {
    std::fprintf(stderr, "[gpurdp] no arranca; se queda SoftRDP\n");
    destroy(*g); delete g; g = nullptr;
    return false;
  }
  g->shared = {(void*)g->inst, (void*)g->phys, (void*)g->dev, g->qfamily, (void*)g->queue};
  g_live.store(true, std::memory_order_release);
  // Resumen al salir: prueba de que los rellenos pasaron de verdad por la GPU. Solo cuenta;
  // destruir Vulkan aqui seria pisar a hilos que aun pueden estar vivos.
  std::atexit([] {
    if(g) std::fprintf(stderr, "[gpurdp] rellenos=%llu triangulos=%llu (con textura %llu, instantaneas TMEM %llu) vaciados=%llu\n",
                       (unsigned long long)g->nFill, (unsigned long long)g->nTri,
               (unsigned long long)g->nTex, (unsigned long long)g->nSlot, (unsigned long long)g->nFlush);
  if(g) std::fprintf(stderr, "[gpurdp] tiempo vaciados ms: subir=%.1f grabar=%.1f esperar=%.1f bajar=%.1f\n",
                    g->tUp / 1e6, g->tRec / 1e6, g->tWait / 1e6, g->tDown / 1e6);
  if(g && g->qpool) std::fprintf(stderr, "[gpurdp] tiempo GPU ms: subir=%.1f despachos=%.1f bajar=%.1f\n",
                               g->gUp / 1e6, g->gRun / 1e6, g->gDown / 1e6);
  if(g) std::fprintf(stderr, "[gpurdp] primitivas=%llu barreras=%llu tramos=%llu\n", (unsigned long long)g->nOps,
                    (unsigned long long)g->nBar, (unsigned long long)g->nDisp);
  });
  return true;
}

auto shutdown() -> void {
  if(!g) return;
  g_live.store(false, std::memory_order_release);
  std::fprintf(stderr, "[gpurdp] rellenos=%llu triangulos=%llu (con textura %llu, instantaneas TMEM %llu) vaciados=%llu\n",
               (unsigned long long)g->nFill, (unsigned long long)g->nTri,
               (unsigned long long)g->nTex, (unsigned long long)g->nSlot, (unsigned long long)g->nFlush);
  destroy(*g); delete g; g = nullptr;
}

auto active() -> bool { return g_live.load(std::memory_order_acquire); }

auto sharedVk() -> const SharedVk* { return active() ? &g->shared : nullptr; }

auto queueFill(const FillRect& r) -> void {
  g->ops.push_back({false, (u32)g->q.size()});
  g->q.push_back(r);
  g->nFill++;
}

auto queueTri(const TriRec& t, const u8* tmem) -> bool {
  if(g->tris.size() >= kMaxTri) return false;
  s32 slot = 0;
  if(tmem) {
    // La TMEM suele seguir igual de un triangulo al siguiente: se reutiliza la ultima ranura.
    std::vector<u8>& v = g->tslots;
    const size_t n = v.size() / kTmemBytes;
    const u8* last = n ? v.data() + (n - 1) * kTmemBytes : nullptr;
    if(last && !std::memcmp(last, tmem, 0x1000)) slot = (s32)n - 1;
    else {
      if(n >= kMaxTmem) return false;
      v.resize((n + 1) * kTmemBytes);
      std::memcpy(v.data() + n * kTmemBytes, tmem, 0x1000);
      slot = (s32)n;
      g->nSlot++;
    }
    g->nTex++;
  }
  g->ops.push_back({true, (u32)g->tris.size()});
  g->tris.push_back(t);
  g->tris.back().w[T_TSLOT] = slot;
  g->nTri++;
  return true;
}

auto pending() -> bool { return g && !g->ops.empty(); }

auto hdUpload(const void* tp, double scX, double scY) -> u32 {
  if(!g || !g->triHd || !tp || g->hdFail) return 0;
  Ctx& c = *g;
  if(c.hd.size <= 4) {
    // Primera textura HD: el buffer de verdad. Con la cola vacia no hay command buffer en vuelo
    // que use los conjuntos de descriptores, asi que se pueden reescribir.
    if(!c.ops.empty()) return 0;
    waitIdle(c);   // el lote de alta en vuelo aun usa los sets
    u32 mb = 64;
    if(const char* e = std::getenv("KESTREL_GPURDP_HDMB"); e && e[0]) mb = (u32)std::max(1, std::min(1024, std::atoi(e)));
    Buf nb;
    if(!makeBuf(c, nb, VkDeviceSize(mb) << 20)) {
      freeBuf(c, nb);
      c.hdFail = true;
      std::fprintf(stderr, "[gpurdp] sin memoria para %u MB de texturas HD; van por el CPU\n", mb);
      return 0;
    }
    freeBuf(c, c.hd);
    c.hd = nb;
    VkDescriptorBufferInfo bi = {c.hd.buf, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet wd[2] = {};
    u32 n = 0;
    for(VkDescriptorSet ds : {c.set, c.setHi}) {
      if(!ds) continue;
      wd[n].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; wd[n].dstSet = ds; wd[n].dstBinding = 6;
      wd[n].descriptorCount = 1; wd[n].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; wd[n].pBufferInfo = &bi;
      n++;
    }
    vkUpdateDescriptorSets(c.dev, n, wd, 0, nullptr);
    c.hdMap.clear(); c.hdUsed = 0;
  }
  auto reset = [&] { c.hdMap.clear(); c.hdUsed = 0; c.hdEpoch = texpack::g_epoch; };
  if(c.hdEpoch != texpack::g_epoch) {
    if(!c.ops.empty()) return 0;   // punteros de antes del reinicio: primero vaciar
    waitIdle(c);
    reset();
  }
  u64 bx, by;
  std::memcpy(&bx, &scX, 8); std::memcpy(&by, &scY, 8);
  const auto key = std::make_tuple(tp, bx, by);
  if(auto it = c.hdMap.find(key); it != c.hdMap.end()) return it->second;
  const texpack::Tex& t = *(const texpack::Tex*)tp;
  const u32 nl = (u32)t.lv.size();
  if(!nl) return 0;
  u64 need = 6 + 8ull * nl;
  for(u32 l = 0; l < nl; l++) need += (u64)t.lw[l] * t.lh[l];
  const u64 cap = c.hd.size / 4;
  if(c.hdUsed + need > cap) {
    if(!c.ops.empty() || need > cap) return 0;   // el lote en curso aun lee lo de dentro
    waitIdle(c);
    reset();
  }
  u32* w = (u32*)c.hd.map + c.hdUsed;
  auto putD = [](u32* p, double d) { u64 b; std::memcpy(&b, &d, 8); p[0] = (u32)b; p[1] = (u32)(b >> 32); };
  w[0] = nl; w[1] = 0; putD(w + 2, scX); putD(w + 4, scY);
  u32 data = c.hdUsed + 6 + 8 * nl;
  for(u32 l = 0; l < nl; l++) {
    u32* d = w + 6 + 8 * l;
    d[0] = (u32)t.lw[l]; d[1] = (u32)t.lh[l]; d[2] = data; d[3] = 0;
    // Mismas razones que SoftRdp::hdSample: (double)lw / tx.w y (double)lh / tx.h.
    putD(d + 4, (double)t.lw[l] / t.w); putD(d + 6, (double)t.lh[l] / t.h);
    std::memcpy((u32*)c.hd.map + data, t.lv[l].data(), (size_t)t.lw[l] * t.lh[l] * 4);
    data += (u32)t.lw[l] * (u32)t.lh[l];
  }
  const u32 off = c.hdUsed + 1;
  c.hdUsed = data;
  c.hdDirty = true;
  c.hdMap[key] = off;
  return off;
}

auto flush(u8* rdram, u32 size, u8* hidden, std::vector<TriOut>* outs) -> void {
  if(outs) outs->clear();
  if(!g || g->ops.empty()) return;
  Ctx& c = *g;
  waitIdle(c);
  if(const int r = g_upReq.exchange(-1, std::memory_order_acq_rel); r >= 0) applyUp(c, (u32)r);
  using clk = std::chrono::steady_clock;
  auto ns = [](clk::time_point a, clk::time_point b) { return (u64)std::chrono::duration_cast<std::chrono::nanoseconds>(b - a).count(); };
  const auto t0 = clk::now();
  // Zonas de los triangulos, fundidas: se suben antes (leen color, z y bits ocultos de lo que
  // ya hay) y se bajan despues. La RDRAM del CPU esta al dia al empezar el lote: nada de lo
  // encolado ha tocado aun la RDRAM, y lo que pintan los rellenos encolados delante de un
  // triangulo lo ve ese triangulo en el espejo porque corren antes en la GPU.
  std::vector<std::pair<u32, u32>> zones;
  for(const TriRec& t : c.tris)
    for(int k = 0; k < 2; k++)
      if(t.hi[k] > t.lo[k]) zones.push_back({t.lo[k], std::min(t.hi[k], size)});
  std::sort(zones.begin(), zones.end());
  size_t nz = 0;
  for(auto& z : zones) {
    if(nz && z.first <= zones[nz - 1].second) zones[nz - 1].second = std::max(zones[nz - 1].second, z.second);
    else zones[nz++] = z;
  }
  zones.resize(nz);
  if(c.up) resyncHi(c, rdram, size, hidden);
  for(auto& z : zones) {
    // Bordes a media palabra: los bits ocultos van por media palabra.
    const u32 lo = z.first & ~1u, hi = (z.second + 1) & ~1u;
    std::memcpy(c.ram.map + lo, rdram + lo, hi - lo);
    if(hidden) std::memcpy(c.hid.map + (lo >> 1), hidden + (lo >> 1), (hi - lo) >> 1);
  }
  if(!c.tris.empty()) {
    for(size_t i = 0; i < c.tris.size(); i++) std::memcpy(c.recs.map + i * T_SIZE * 4, c.tris[i].w, T_SIZE * 4);
    std::memset(c.outs.map, 0, c.tris.size() * 8 * 4);
  }
  if(!c.tslots.empty()) std::memcpy(c.tmem.map, c.tslots.data(), c.tslots.size());
  // Memoria no coherente: lo escrito desde el anfitrion se hace visible a mano.
  auto flushHost = [&](Buf& b) {
    if(b.coherent) return;
    VkMappedMemoryRange mr = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
    mr.memory = b.mem; mr.size = VK_WHOLE_SIZE;
    vkFlushMappedMemoryRanges(c.dev, 1, &mr);
  };
  if(!zones.empty()) { flushHost(c.ram); flushHost(c.hid); }
  if(c.up) { flushHost(c.hram); flushHost(c.hhid); }
  if(!c.tris.empty()) { flushHost(c.recs); flushHost(c.outs); }
  if(!c.tslots.empty()) flushHost(c.tmem);
  if(c.hdDirty) { flushHost(c.hd); c.hdDirty = false; }

  const auto t1 = clk::now();
  vkResetCommandBuffer(c.cmd, 0);
  VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  vkBeginCommandBuffer(c.cmd, &bi);
  if(c.qpool) {
    vkCmdResetQueryPool(c.cmd, c.qpool, 0, 4);
    vkCmdWriteTimestamp(c.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, c.qpool, 0);
  }
  // Rangos de bytes que bajan al final: filas de los rellenos y zonas de los triangulos (en el
  // espejo de la RDRAM; los bits ocultos van a la mitad del desplazamiento).
  std::vector<VkBufferCopy> down, downHid;
  for(const FillRect& r : c.q) {
    const u32 n = (r.x1 - r.x0) * r.bpp;
    for(u32 y = r.y0; y < r.y1; y++) {
      const u32 a = r.addr + (y * r.width + r.x0) * r.bpp;
      if(a + n > size) break;
      down.push_back({a, a, n});
      if(r.bpp == 2 && hidden && (n >> 1)) downHid.push_back({a >> 1, a >> 1, n >> 1});
    }
  }
  if(c.local) {
    // Subida por DMA a los gemelos: zonas, registros, resultados a cero y TMEM.
    std::vector<VkBufferCopy> up, upHid;
    for(auto& z : zones) {
      const u32 lo = z.first & ~1u, hi = (z.second + 1) & ~1u;
      up.push_back({lo, lo, hi - lo});
      if(hidden && ((hi - lo) >> 1)) upHid.push_back({lo >> 1, lo >> 1, (hi - lo) >> 1});
    }
    down.insert(down.end(), up.begin(), up.end());
    downHid.insert(downHid.end(), upHid.begin(), upHid.end());
    mergeCopies(up); mergeCopies(upHid); mergeCopies(down); mergeCopies(downHid);
    if(!up.empty()) vkCmdCopyBuffer(c.cmd, c.ram.buf, c.ram.dbuf, (u32)up.size(), up.data());
    if(!upHid.empty()) vkCmdCopyBuffer(c.cmd, c.hid.buf, c.hid.dbuf, (u32)upHid.size(), upHid.data());
    if(!c.tris.empty()) {
      VkBufferCopy cp = {0, 0, c.tris.size() * T_SIZE * 4};
      vkCmdCopyBuffer(c.cmd, c.recs.buf, c.recs.dbuf, 1, &cp);
      vkCmdFillBuffer(c.cmd, c.outs.dbuf, 0, c.tris.size() * 8 * 4, 0);
    }
    if(!c.tslots.empty()) {
      VkBufferCopy cp = {0, 0, c.tslots.size()};
      vkCmdCopyBuffer(c.cmd, c.tmem.buf, c.tmem.dbuf, 1, &cp);
    }
    barrier(c.cmd, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
  }
  if(c.qpool) vkCmdWriteTimestamp(c.cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, c.qpool, 1);
  recordOps(c, true);
  if(c.qpool) vkCmdWriteTimestamp(c.cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, c.qpool, 2);
  if(c.local) {
    // Bajada por DMA al intermediario, a los mismos desplazamientos.
    barrier(c.cmd, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    if(!down.empty()) vkCmdCopyBuffer(c.cmd, c.ram.dbuf, c.ram.buf, (u32)down.size(), down.data());
    if(!downHid.empty()) vkCmdCopyBuffer(c.cmd, c.hid.dbuf, c.hid.buf, (u32)downHid.size(), downHid.data());
    if(!c.tris.empty()) {
      VkBufferCopy cp = {0, 0, c.tris.size() * 8 * 4};
      vkCmdCopyBuffer(c.cmd, c.outs.dbuf, c.outs.buf, 1, &cp);
    }
    barrier(c.cmd, VK_ACCESS_HOST_READ_BIT, VK_PIPELINE_STAGE_HOST_BIT,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
  } else {
    barrier(c.cmd, VK_ACCESS_HOST_READ_BIT, VK_PIPELINE_STAGE_HOST_BIT);
  }
  if(c.qpool) vkCmdWriteTimestamp(c.cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, c.qpool, 3);
  vkEndCommandBuffer(c.cmd);
  VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1; si.pCommandBuffers = &c.cmd;
  const auto t2 = clk::now();
  queueLock();
  VkResult sr = vkQueueSubmit(c.queue, 1, &si, c.fence);
  queueUnlock();
  if(sr != VK_SUCCESS) {
    std::fprintf(stderr, "[gpurdp] vkQueueSubmit fallo (%d)\n", (int)sr);
    if(outs) outs->assign(c.tris.size(), TriOut{});
    c.q.clear(); c.tris.clear(); c.ops.clear(); c.tslots.clear(); return;
  }
  // KESTREL_GPURDP_SPIN=1: sondeo activo del fence en vez de dormir en el driver (A/B de la
  // latencia de despertar; el hilo que espera no tiene otra cosa que hacer).
  static const bool spin = [] { const char* e = std::getenv("KESTREL_GPURDP_SPIN"); return e && e[0] && e[0] != '0'; }();
  VkResult wr;
  if(spin) { while((wr = vkGetFenceStatus(c.dev, c.fence)) == VK_NOT_READY) {} }
  else wr = vkWaitForFences(c.dev, 1, &c.fence, VK_TRUE, ~0ull);
  vkResetFences(c.dev, 1, &c.fence);
  // Dispositivo perdido (TDR del driver, GPU colgada): el espejo no tiene el trabajo hecho y
  // volcarlo a RDRAM pisaria el framebuffer del invitado con basura. Se tira el lote.
  if(wr != VK_SUCCESS) {
    static bool said = false;
    if(!said) { said = true; std::fprintf(stderr, "[gpurdp] espera del fence fallo (%d): lote descartado\n", (int)wr); }
    if(outs) outs->assign(c.tris.size(), TriOut{});
    c.q.clear(); c.tris.clear(); c.ops.clear(); c.tslots.clear(); return;
  }
  const auto t3 = clk::now();
  if(c.qpool) {
    u64 ts[4] = {};
    if(vkGetQueryPoolResults(c.dev, c.qpool, 0, 4, sizeof ts, ts, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
      c.gUp += (u64)((ts[1] - ts[0]) * c.tsPeriod);
      c.gRun += (u64)((ts[2] - ts[1]) * c.tsPeriod);
      c.gDown += (u64)((ts[3] - ts[2]) * c.tsPeriod);
    }
  }
  auto invalidate = [&](Buf& b) {
    if(b.coherent) return;
    VkMappedMemoryRange mr = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
    mr.memory = b.mem; mr.size = VK_WHOLE_SIZE;
    vkInvalidateMappedMemoryRanges(c.dev, 1, &mr);
  };
  invalidate(c.ram); invalidate(c.hid); invalidate(c.outs);
  if(c.up) { invalidate(c.hram); invalidate(c.hhid); }
  // De vuelta solo los bytes de las primitivas: el resto del espejo puede estar viejo.
  for(const FillRect& r : c.q) {
    const u32 n = (r.x1 - r.x0) * r.bpp;
    for(u32 y = r.y0; y < r.y1; y++) {
      const u32 a = r.addr + (y * r.width + r.x0) * r.bpp;
      if(a + n > size) break;
      std::memcpy(rdram + a, c.ram.map + a, n);
      if(r.bpp == 2 && hidden) std::memcpy(hidden + (a >> 1), c.hid.map + (a >> 1), n >> 1);
    }
  }
  (void)down;
  for(auto& z : zones) {
    const u32 lo = z.first & ~1u, hi = (z.second + 1) & ~1u;
    std::memcpy(rdram + lo, c.ram.map + lo, hi - lo);
    if(hidden) std::memcpy(hidden + (lo >> 1), c.hid.map + (lo >> 1), (hi - lo) >> 1);
  }
  if(outs) {
    // Ocho palabras por triangulo en el buffer (tri.comp), seis utiles.
    outs->resize(c.tris.size());
    for(size_t i = 0; i < c.tris.size(); i++) std::memcpy(&(*outs)[i], c.outs.map + i * 8 * 4, sizeof(TriOut));
  }
  c.nOps += c.ops.size();
  c.q.clear(); c.tris.clear(); c.ops.clear(); c.tslots.clear();
  c.nFlush++;
  const auto t4 = clk::now();
  c.tUp += ns(t0, t1); c.tRec += ns(t1, t2); c.tWait += ns(t2, t3); c.tDown += ns(t3, t4);
}


// ---- Modo sombra (con escalado) ----
// El CPU (SoftRdp) pinta la RDRAM a 1x, bit a bit como siempre, y cada primitiva que la GPU
// sabe pintar se encola ademas aqui solo para la copia de alta. El lote se envia al final de
// cada run() del RDP y NO se espera: nada vuelve a la RDRAM, asi que no hay ida y vuelta por
// tramo (con escalado eran todos sincronos: SM64 x4 iba a la mitad de velocidad). Se espera su
// fence al enviar el siguiente, cuando el CPU ya ha pintado el tramo de despues.
// Espejo (c.ram/c.hid, que en este modo la GPU no lee) = lo que dejo el RDP. Antes de encolar
// una primitiva se compara su caja (con el pixel de margen de boxOf) con la RDRAM: lo distinto
// lo escribio otro y va en un parche que replica el pixel en su bloque de alta. Despues de
// pintarla el CPU (al encolar la siguiente o al enviar), su caja pasa al espejo.
namespace {

auto triRects(const TriRec& t, std::vector<Ctx::Rect>& out) -> void {
  const s32* w = t.w;
  if(w[T_BW] <= 0 || w[T_BH] <= 0) return;
  const u32 ciw = (u32)w[T_CIW];
  const u32 cbpp = w[T_CISZ] == 3 ? 4u : w[T_CISZ] == 1 ? 1u : 2u;
  const s32 x0 = std::max(w[T_BX] - 1, 0), x1 = std::min(w[T_BX] + w[T_BW] + 1, (s32)ciw);
  const s32 y0 = std::max(w[T_BY] - 1, 0), y1 = w[T_BY] + w[T_BH] + 1;
  if(x1 <= x0 || y1 <= y0) return;
  if(t.hi[0] > t.lo[0]) out.push_back({(u32)w[T_CI], ciw * cbpp, cbpp, (u32)x0, (u32)x1, (u32)y0, (u32)y1});
  if(t.hi[1] > t.lo[1]) out.push_back({(u32)w[T_ZI], ciw * 2, 2u, (u32)x0, (u32)x1, (u32)y0, (u32)y1});
}

// Recorre las filas de la caja dentro de la RDRAM: f(direccion, bytes).
template<class F> auto eachRow(const Ctx::Rect& r, u32 size, F&& f) -> void {
  const u64 n = (u64)(r.x1 - r.x0) * r.bpp;
  for(u32 y = r.y0; y < r.y1; y++) {
    const u64 a = (u64)r.base + (u64)y * r.row + (u64)r.x0 * r.bpp;
    if(a + n > size) break;
    f((u32)a, (u32)n);
  }
}

auto commitRect(Ctx& c, const u8* rdram, u32 size, const u8* hidden, const Ctx::Rect& r) -> void {
  const bool hidOk = hidden && r.bpp == 2;
  eachRow(r, size, [&](u32 a, u32 n) {
    std::memcpy(c.ram.map + a, rdram + a, n);
    if(hidOk) std::memcpy(c.hid.map + (a >> 1), hidden + (a >> 1), n >> 1);
  });
}

auto diffRect(Ctx& c, const u8* rdram, u32 size, const u8* hidden, const Ctx::Rect& r,
              std::vector<Ctx::Patch>& out) -> void {
  const bool hidOk = hidden && r.bpp == 2;
  eachRow(r, size, [&](u32 a0, u32 n) {
    if(!std::memcmp(rdram + a0, c.ram.map + a0, n)
       && (!hidOk || !std::memcmp(hidden + (a0 >> 1), c.hid.map + (a0 >> 1), n >> 1))) return;
    for(u32 a = a0; a + r.bpp <= a0 + n; a += r.bpp) {
      const bool dc = std::memcmp(rdram + a, c.ram.map + a, r.bpp) != 0;
      const bool dh = hidOk && hidden[a >> 1] != c.hid.map[a >> 1];
      if(!dc && !dh) continue;
      Ctx::Patch p{a, (u8)r.bpp, (u8)hidOk, hidOk ? hidden[a >> 1] : (u8)0, {}};
      std::memcpy(p.v, rdram + a, r.bpp);
      out.push_back(p);
      std::memcpy(c.ram.map + a, rdram + a, r.bpp);   // el parche ya lleva el valor
      if(hidOk) c.hid.map[a >> 1] = hidden[a >> 1];
    }
  });
}

// Antes de encolar: la primitiva anterior al espejo, sitio en la cola, y los parches de lo que
// otro escribio en la caja de esta. Un parche detras de primitivas ya encoladas va en el lote
// siguiente (si no, se aplicaria antes que ellas).
auto shadowPre(Ctx& c, const u8* rdram, u32 size, const u8* hidden, const std::vector<Ctx::Rect>& rs,
               bool tex) -> void {
  for(const Ctx::Rect& r : c.last) commitRect(c, rdram, size, hidden, r);
  c.last.clear();
  if(c.tris.size() >= kMaxTri || (tex && c.tslots.size() / kTmemBytes >= kMaxTmem))
    submitHi(rdram, size, hidden);
  static thread_local std::vector<Ctx::Patch> np;
  np.clear();
  for(const Ctx::Rect& r : rs) diffRect(c, rdram, size, hidden, r, np);
  if(!np.empty() && !c.ops.empty()) submitHi(rdram, size, hidden);
  c.patches.insert(c.patches.end(), np.begin(), np.end());
  c.last = rs;
}

}  // namespace

auto queueTriHi(const TriRec& t, const u8* tmem, const u8* rdram, u32 size, const u8* hidden) -> void {
  if(!g) return;
  Ctx& c = *g;
  static thread_local std::vector<Ctx::Rect> rs;
  rs.clear();
  triRects(t, rs);
  shadowPre(c, rdram, size, hidden, rs, tmem != nullptr);
  if(!queueTri(t, tmem)) { submitHi(rdram, size, hidden); queueTri(t, tmem); }
}

auto queueFillHi(const FillRect& f, const u8* rdram, u32 size, const u8* hidden) -> void {
  if(!g) return;
  Ctx& c = *g;
  std::vector<Ctx::Rect> rs = {{f.addr, f.width * f.bpp, f.bpp, f.x0, f.x1, f.y0, f.y1}};
  shadowPre(c, rdram, size, hidden, rs, false);
  queueFill(f);
}

auto submitHi(const u8* rdram, u32 size, const u8* hidden) -> void {
  if(!g) return;
  Ctx& c = *g;
  for(const Ctx::Rect& r : c.last) commitRect(c, rdram, size, hidden, r);
  c.last.clear();
  if(c.ops.empty() && c.patches.empty()) return;
  using clk = std::chrono::steady_clock;
  auto ns = [](clk::time_point a, clk::time_point b) { return (u64)std::chrono::duration_cast<std::chrono::nanoseconds>(b - a).count(); };
  waitIdle(c);
  const auto t0 = clk::now();
  if(const int r = g_upReq.exchange(-1, std::memory_order_acq_rel); r >= 0) applyUp(c, (u32)r);
  auto drop = [&] { c.q.clear(); c.tris.clear(); c.ops.clear(); c.tslots.clear(); c.patches.clear(); };
  if(!c.up) { drop(); return; }   // escalado apagado: la RDRAM ya la pinto el CPU
  const u32 q2 = 2 * c.up, nb = 1u << q2;
  for(const Ctx::Patch& p : c.patches) {
    u8* d = c.hram.map + ((size_t)p.a << q2);
    for(u32 j = 0; j < nb; j++) std::memcpy(d + j * p.bpp, p.v, p.bpp);
    if(p.hasHid) std::memset(c.hhid.map + ((size_t)(p.a >> 1) << q2), p.hid, nb);
  }
  if(!c.patches.empty()) { hostFlush(c, c.hram); hostFlush(c, c.hhid); }
  c.patches.clear();
  if(c.ops.empty()) return;
  if(!c.tris.empty()) {
    for(size_t i = 0; i < c.tris.size(); i++) std::memcpy(c.recs.map + i * T_SIZE * 4, c.tris[i].w, T_SIZE * 4);
    hostFlush(c, c.recs);
  }
  if(!c.tslots.empty()) { std::memcpy(c.tmem.map, c.tslots.data(), c.tslots.size()); hostFlush(c, c.tmem); }
  if(c.hdDirty) { hostFlush(c, c.hd); c.hdDirty = false; }
  const auto t1 = clk::now();
  vkResetCommandBuffer(c.cmd, 0);
  VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  vkBeginCommandBuffer(c.cmd, &bi);
  if(c.local && (!c.tris.empty() || !c.tslots.empty())) {
    if(!c.tris.empty()) {
      VkBufferCopy cp = {0, 0, c.tris.size() * T_SIZE * 4};
      vkCmdCopyBuffer(c.cmd, c.recs.buf, c.recs.dbuf, 1, &cp);
    }
    if(!c.tslots.empty()) {
      VkBufferCopy cp = {0, 0, c.tslots.size()};
      vkCmdCopyBuffer(c.cmd, c.tmem.buf, c.tmem.dbuf, 1, &cp);
    }
    barrier(c.cmd, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
  }
  recordOps(c, false);
  // Lo que lee el presentador (scanoutHi, por el puntero del anfitrion) visible al acabar.
  barrier(c.cmd, VK_ACCESS_HOST_READ_BIT, VK_PIPELINE_STAGE_HOST_BIT);
  vkEndCommandBuffer(c.cmd);
  VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1; si.pCommandBuffers = &c.cmd;
  const auto t2 = clk::now();
  queueLock();
  const VkResult sr = vkQueueSubmit(c.queue, 1, &si, c.fence);
  queueUnlock();
  if(sr != VK_SUCCESS) {
    static bool said = false;
    if(!said) { said = true; std::fprintf(stderr, "[gpurdp] vkQueueSubmit del lote de alta fallo (%d)\n", (int)sr); }
  } else {
    c.inflight = true;
  }
  c.nOps += c.ops.size();
  c.nFlush++;
  drop();
  c.tUp += ns(t0, t1); c.tRec += ns(t1, t2);
}

}  // namespace kestrel::gpurdp
