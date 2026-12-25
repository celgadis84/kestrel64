#include "present.hpp"
#include "../core/memory.hpp"
#include "../core/runtime.hpp"
#include "../ui/menu.hpp"
#include "../net/netplay.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <cmath>
#include <mutex>
#include <numeric>
#include <string>

#ifdef KESTREL_GPURDP
// volk *defines* the vk* symbols as function POINTER VARIABLES. present.cpp
// must see the matching declarations (VK_NO_PROTOTYPES → pointers, from volk.h), or a call
// like vkCreateInstance(...) would jump to the pointer's storage address and execute its
// bytes (DEP fault). volk.h pulls in the Vulkan headers, so GLFW picks up the VK types too.
#define VK_NO_PROTOTYPES
#include <volk.h>
#define GLFW_INCLUDE_NONE   // sin <GL/gl.h>: en Linux solo esta si hay cabeceras de escritorio
#include <GLFW/glfw3.h>
#include "../gpurdp/gpurdp.hpp"
#else
#define GLFW_INCLUDE_VULKAN
#define GLFW_INCLUDE_NONE   // GLFW_INCLUDE_VULKAN no quita <GL/gl.h>
#include <GLFW/glfw3.h>
#include "../gpurdp/gpurdp.hpp"
#endif

#ifdef _WIN32
// El HWND de la ventana de GLFW, que es lo unico que necesita la barra de menu. Va al final
// del bloque de includes y con NOMINMAX porque glfw3native.h arrastra <windows.h>, y sus
// macros (min/max/near/far) pisan a las cabeceras de la biblioteca estandar si van antes.
#define GLFW_EXPOSE_NATIVE_WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <GLFW/glfw3native.h>
#else
#include "../ui/overlay.hpp"   // menu y respaldo OpenGL fuera de Windows
#endif
#include "vifilter.hpp"
#include "postfx.hpp"

namespace kestrel {

// N64 VI output is nominally 320x240; VI_WIDTH gives the real line stride.
static constexpr u32 kSrcW = 320;
static constexpr u32 kSrcH = 240;
// Cota de cordura para la imagen fuente. El VI no saca mas que 640 pixeles activos de ancho
// y 576 lineas (PAL entrelazado); con el backend de GPU el scanout ya llega a esa
// resolucion. Solo esta para que un VI_WIDTH basura (registro a medio escribir) no intente
// reservar una imagen absurda.
// Con el escalado interno del GPU-RDP (x4 de 640x480, x8 de 320x240) el cuadro llega a
// 2560x1920; mas alla, scanoutHi baja el factor de salida.
static constexpr u32 kMaxSrcW = 2560;
static constexpr u32 kMaxSrcH = 2048;
static constexpr int kScale = 2;   // window = 640x480

// Pantalla partida en red: el trozo de cada jugador se amplia a la ventana con la forma
// que tenia en la tele (media pantalla de un 4:3 es 8:3, no 4:3). Lo fija pumpFrame.
static u32 s_cropW = 1, s_cropH = 1, s_fullW = 1, s_fullH = 1;
static auto effAspect(int& aw, int& ah) -> void {
  aw = rt::aspectW.load(std::memory_order_relaxed);
  ah = rt::aspectH.load(std::memory_order_relaxed);
  if(aw <= 0 || ah <= 0 || (s_cropW == s_fullW && s_cropH == s_fullH)) return;
  u64 a = (u64)aw * s_cropW * s_fullH, b = (u64)ah * s_cropH * s_fullW;
  const u64 g = std::gcd(a, b);
  a /= g; b /= g;
  while(a > (1u << 20) || b > (1u << 20)) { a >>= 1; b >>= 1; }
  aw = (int)(a ? a : 1); ah = (int)(b ? b : 1);
}

// All Vulkan state for the presenter lives here; torn down in reverse order.
// Named (not anonymous) so present.hpp can hold an opaque Vk* pimpl.
struct Vk {
  GLFWwindow* win = nullptr;
  bool fullscreen = false;   // la ventana cubre el monitor: el menu no la agranda
  VkInstance instance = VK_NULL_HANDLE;
  VkSurfaceKHR surface = VK_NULL_HANDLE;
  VkPhysicalDevice phys = VK_NULL_HANDLE;
  VkDevice dev = VK_NULL_HANDLE;
  u32 qfamily = 0;
  VkQueue queue = VK_NULL_HANDLE;

  VkSwapchainKHR swap = VK_NULL_HANDLE;
  VkFormat swapFormat = VK_FORMAT_UNDEFINED;
  VkExtent2D extent = {};
  bool needRecreate = false;   // el present pidio rehacer la cadena
  std::vector<VkImage> swapImages;

  // Host-visible source image holding the current N64 frame (R8G8B8A8).
  VkImage srcImage = VK_NULL_HANDLE;
  VkDeviceMemory srcMem = VK_NULL_HANDLE;
  void* srcMapped = nullptr;
  VkDeviceSize srcRowPitch = 0;
  u32 srcW = kSrcW, srcH = kSrcH;

  VkCommandPool pool = VK_NULL_HANDLE;
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  VkSemaphore semAcquire = VK_NULL_HANDLE, semRender = VK_NULL_HANDLE;
  VkFence fence = VK_NULL_HANDLE;

  postfx::State* fx = nullptr;   // filtros de presentacion; nullptr = la GPU no los admite

  bool shared = false;        // instancia/dispositivo prestados por GPU-RDP: no destruir
  bool presentable = false;   // false → surface unusable (e.g. no desktop session); compose only
  // Sin Vulkan utilizable (no hay vulkan-1.dll, driver sin Vulkan, sin dispositivo): la
  // ventana sigue abriendose y el cuadro se presenta por GDI (StretchDIBits). Asi un unico
  // .exe vale para cualquier maquina; SoftRDP rasteriza en CPU y GPU-RDP ya se cae solo.
  bool gdi = false;
};

namespace {

auto findMemType(VkPhysicalDevice pd, u32 typeBits, VkMemoryPropertyFlags want) -> u32 {
  VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(pd, &mp);
  for(u32 i = 0; i < mp.memoryTypeCount; i++)
    if((typeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
  return ~0u;
}

auto barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to,
             VkAccessFlags srcA, VkAccessFlags dstA, VkPipelineStageFlags srcS, VkPipelineStageFlags dstS) -> void {
  VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
  b.oldLayout = from; b.newLayout = to;
  b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = img;
  b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
  b.srcAccessMask = srcA; b.dstAccessMask = dstA;
  vkCmdPipelineBarrier(cb, srcS, dstS, 0, 0, nullptr, 0, nullptr, 1, &b);
}

auto createSwapchain(Vk& v, bool quiet = false) -> bool {
  VkSurfaceCapabilitiesKHR caps;
  VkResult rc = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(v.phys, v.surface, &caps);
  if(!quiet)
    std::fprintf(stderr, "[video] surfaceCaps rc=%d minImg=%u maxImg=%u curExt=%ux%u\n",
               rc, caps.minImageCount, caps.maxImageCount, caps.currentExtent.width, caps.currentExtent.height);
  // A broken surface (VK_ERROR_UNKNOWN etc.) yields garbage caps; a swapchain
  // built on it crashes the driver in vkAcquireNextImageKHR. Bail to compose-only.
  if(rc != VK_SUCCESS) { std::fprintf(stderr, "[video] surface unusable; compose-only (no window present)\n"); return false; }

  u32 nfmt = 0; vkGetPhysicalDeviceSurfaceFormatsKHR(v.phys, v.surface, &nfmt, nullptr);
  std::vector<VkSurfaceFormatKHR> fmts(nfmt);
  vkGetPhysicalDeviceSurfaceFormatsKHR(v.phys, v.surface, &nfmt, fmts.data());
  if(!quiet) std::fprintf(stderr, "[video] surfaceFormats=%u\n", nfmt);
  if(nfmt == 0) return false;
  VkSurfaceFormatKHR pick = fmts[0];
  for(auto& f : fmts) if(f.format == VK_FORMAT_B8G8R8A8_UNORM) { pick = f; break; }
  v.swapFormat = pick.format;

  int fbw, fbh; glfwGetFramebufferSize(v.win, &fbw, &fbh);
  v.extent = caps.currentExtent.width != 0xffffffffu ? caps.currentExtent
             : VkExtent2D{ (u32)fbw, (u32)fbh };
  if(v.extent.width == 0 || v.extent.height == 0) v.extent = { kSrcW * kScale, kSrcH * kScale };

  u32 imgCount = caps.minImageCount + 1;
  if(caps.maxImageCount && imgCount > caps.maxImageCount) imgCount = caps.maxImageCount;

  VkSwapchainCreateInfoKHR ci = { VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR };
  ci.surface = v.surface;
  ci.minImageCount = imgCount;
  ci.imageFormat = pick.format;
  ci.imageColorSpace = pick.colorSpace;
  ci.imageExtent = v.extent;
  ci.imageArrayLayers = 1;
  ci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
  ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
  ci.preTransform = caps.currentTransform;
  ci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
  // FIFO bloquea DENTRO del driver hasta el vblank, y el present corre bajo el candado de la
  // cola que GPU-RDP usa para TODOS sus envios (ver gpurdp::queueLock). O sea que con vsync
  // duro el hilo del RDP se queda fuera del candado hasta 16,7 ms por campo, y detras de el se
  // para el invitado entero. Sin ventana ese candado no se coge nunca: esa es exactamente la
  // diferencia entre 9,9 s (sin ventana) y >120 s (con ventana) por el mismo trabajo de PD.
  // MAILBOX presenta sin bloquear y sin rasgar; IMMEDIATE tampoco bloquea. FIFO queda de
  // ultimo recurso (lo unico que el estandar garantiza) y como opcion con KESTREL_VSYNC=1.
  static const bool forceFifo = []{ const char* e = std::getenv("KESTREL_VSYNC"); return e && e[0] == '1'; }();
  ci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
  if(!forceFifo) {
    u32 nmodes = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(v.phys, v.surface, &nmodes, nullptr);
    std::vector<VkPresentModeKHR> modes(nmodes);
    if(nmodes) vkGetPhysicalDeviceSurfacePresentModesKHR(v.phys, v.surface, &nmodes, modes.data());
    auto has = [&](VkPresentModeKHR m) {
      for(auto x : modes) if(x == m) return true;
      return false;
    };
    if(has(VK_PRESENT_MODE_MAILBOX_KHR)) ci.presentMode = VK_PRESENT_MODE_MAILBOX_KHR;
    else if(has(VK_PRESENT_MODE_IMMEDIATE_KHR)) ci.presentMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
  }
  // MAILBOX necesita al menos tres imagenes para no degradarse a FIFO.
  if(ci.presentMode == VK_PRESENT_MODE_MAILBOX_KHR && ci.minImageCount < 3) {
    ci.minImageCount = caps.maxImageCount && caps.maxImageCount < 3 ? caps.maxImageCount : 3;
  }
  if(!quiet) std::fprintf(stderr, "[video] presentMode=%d (FIFO=%d MAILBOX=%d IMMEDIATE=%d)\n",
                          (int)ci.presentMode, (int)VK_PRESENT_MODE_FIFO_KHR,
                          (int)VK_PRESENT_MODE_MAILBOX_KHR, (int)VK_PRESENT_MODE_IMMEDIATE_KHR);
  ci.clipped = VK_TRUE;
  VkResult sc = vkCreateSwapchainKHR(v.dev, &ci, nullptr, &v.swap);
  if(!quiet)
    std::fprintf(stderr, "[video] createSwapchain rc=%d ext=%ux%u fmt=%d imgCount=%u\n",
               sc, v.extent.width, v.extent.height, pick.format, imgCount);
  if(sc != VK_SUCCESS) return false;

  u32 n = 0; vkGetSwapchainImagesKHR(v.dev, v.swap, &n, nullptr);
  v.swapImages.resize(n);
  vkGetSwapchainImagesKHR(v.dev, v.swap, &n, v.swapImages.data());
  return true;
}

// Rehacer la cadena de intercambio con el tamano actual de la ventana.
//
// El blit de presentacion escala del framebuffer del guest al `extent` DE LA CADENA, y ese
// extent se fija cuando la cadena se crea. Una ventana redimensionada (o puesta a pantalla
// completa) seguia presentando contra el tamano viejo: lo que se veia era el compositor
// estirando o recortando una imagen del tamano equivocado. Hay que rehacerla cuando el
// tamano cambia y cuando el driver dice OUT_OF_DATE.
//
// La cola grafica puede ser la de GPU-RDP (ver initVulkan). vkQueueSubmit y
// vkQueuePresentKHR sobre una misma cola no son seguros entre hilos, y GPU-RDP submite desde
// el hilo del RDP mientras esto corre en el de la ventana: sin el candado el driver pierde el
// dispositivo. Con contexto propio no hay contienda y el guarda no hace nada.
struct QueueGuard {
  bool on;
  explicit QueueGuard(bool shared) : on(shared) { if(on) gpurdp::queueLock(); }
  ~QueueGuard() { if(on) gpurdp::queueUnlock(); }
};

// vkDeviceWaitIdle primero: las imagenes viejas pueden seguir en vuelo en la cola. Pide
// sincronizacion externa de TODAS las colas del dispositivo, asi que con el dispositivo de
// GPU-RDP va bajo el mismo candado que sus envios.
//
// La cadena vieja se destruye ANTES de crear la nueva: se crea sin `oldSwapchain`, y una
// superficie con otra cadena viva da VK_ERROR_NATIVE_WINDOW_IN_USE_KHR en muchos drivers. Si
// la creacion falla `v.swap` queda nulo y presentFrame lo reintenta en vez de adquirir de el.
auto recreateSwapchain(Vk& v) -> bool {
  { QueueGuard qg(v.shared); vkDeviceWaitIdle(v.dev); }
#ifndef _WIN32
  ui::overlay::releaseSwapchain();   // sus vistas y framebuffers cuelgan de la cadena vieja
#endif
  if(v.swap != VK_NULL_HANDLE) vkDestroySwapchainKHR(v.dev, v.swap, nullptr);
  v.swap = VK_NULL_HANDLE;
  v.swapImages.clear();
  bool ok = createSwapchain(v, /*quiet=*/true);
  if(!ok) v.swap = VK_NULL_HANDLE;
#ifndef _WIN32
  if(ok) ui::overlay::attachSwapchain(v.swapFormat, v.swapImages, v.extent);
#endif
  // Una linea por recreacion, no por frame: solo ocurre al redimensionar o cuando el driver
  // marca la cadena obsoleta, y es justo lo que hace falta ver si la ventana sale mal. Los
  // reintentos fallidos seguidos no se repiten.
  static bool lastOk = true;
  if(ok || lastOk)
    std::fprintf(stderr, "[video] swapchain recreado %ux%u ok=%d\n", v.extent.width, v.extent.height, (int)ok);
  lastOk = ok;
  return ok;
}

// La imagen fuente es del tamano EXACTO del cuadro del invitado, y se rehace cuando ese
// tamano cambia. Antes era fija de 320x240 y el cuadro se recortaba contra ella: con el
// backend de GPU, que entrega el scanout del VI ya a 640x480, se veia el cuarto superior
// izquierdo de la imagen y nada mas. Un juego de alta resolucion por SoftRDP (VI_WIDTH 640)
// perdia la mitad derecha por lo mismo.
static auto destroySrcImage(Vk& v) -> void {
  if(v.srcMapped) { vkUnmapMemory(v.dev, v.srcMem); v.srcMapped = nullptr; }
  if(v.srcImage) { vkDestroyImage(v.dev, v.srcImage, nullptr); v.srcImage = VK_NULL_HANDLE; }
  if(v.srcMem)   { vkFreeMemory(v.dev, v.srcMem, nullptr);     v.srcMem = VK_NULL_HANDLE; }
}

static auto createSrcImage(Vk& v, u32 w, u32 h) -> bool {
  if(w == 0) w = kSrcW;
  if(h == 0) h = kSrcH;
  if(w > kMaxSrcW) w = kMaxSrcW;
  if(h > kMaxSrcH) h = kMaxSrcH;
  destroySrcImage(v);
  v.srcW = w; v.srcH = h;

  // Host-visible linear source image we write the N64 frame into and blit from.
  VkImageCreateInfo ii = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
  ii.imageType = VK_IMAGE_TYPE_2D;
  ii.format = VK_FORMAT_R8G8B8A8_UNORM;
  ii.extent = { v.srcW, v.srcH, 1 };
  ii.mipLevels = 1; ii.arrayLayers = 1;
  ii.samples = VK_SAMPLE_COUNT_1_BIT;
  ii.tiling = VK_IMAGE_TILING_LINEAR;
  ii.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
  ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  if(vkCreateImage(v.dev, &ii, nullptr, &v.srcImage) != VK_SUCCESS) return false;
  VkMemoryRequirements mr; vkGetImageMemoryRequirements(v.dev, v.srcImage, &mr);
  u32 mt = findMemType(v.phys, mr.memoryTypeBits,
                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
  if(mt == ~0u) { std::fprintf(stderr, "[video] no host-visible memory\n"); return false; }
  VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
  ai.allocationSize = mr.size; ai.memoryTypeIndex = mt;
  if(vkAllocateMemory(v.dev, &ai, nullptr, &v.srcMem) != VK_SUCCESS) return false;
  vkBindImageMemory(v.dev, v.srcImage, v.srcMem, 0);
  vkMapMemory(v.dev, v.srcMem, 0, mr.size, 0, &v.srcMapped);
  VkImageSubresource sub = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0 };
  VkSubresourceLayout sl; vkGetImageSubresourceLayout(v.dev, v.srcImage, &sub, &sl);
  v.srcRowPitch = sl.rowPitch;

  // Move the source image into GENERAL once; it stays there (host writes + blit src).
  VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  vkBeginCommandBuffer(v.cmd, &bi);
  barrier(v.cmd, v.srcImage, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
          0, VK_ACCESS_HOST_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_HOST_BIT);
  vkEndCommandBuffer(v.cmd);
  VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
  si.commandBufferCount = 1; si.pCommandBuffers = &v.cmd;
  {
    QueueGuard qg(v.shared);
    vkQueueSubmit(v.queue, 1, &si, VK_NULL_HANDLE);
    vkQueueWaitIdle(v.queue);
  }
  return true;
}

auto initVulkan(Vk& v) -> bool {
  // Con GPU-RDP activo hay que COMPARTIR su contexto Vulkan en vez de crear uno propio:
  // volk resuelve todos los vk* en UNA tabla global de punteros, asi que el segundo contexto
  // que se carga pisa las entradas del primero y la siguiente llamada del otro salta a un
  // puntero nulo. La caida al abrir la ventana con el RDP en GPU era exactamente eso (host RIP 0).
  // De paso ahorra un dispositivo logico entero en la GPU.
  const gpurdp::SharedVk* sh = gpurdp::sharedVk();
  if(sh) {
    v.shared   = true;
    v.instance = (VkInstance)sh->instance;
    v.phys     = (VkPhysicalDevice)sh->gpu;
    v.dev      = (VkDevice)sh->device;
    v.qfamily  = sh->queueFamily;
    v.queue    = (VkQueue)sh->queue;
  }
  // Cualquier fallo de Vulkan de aqui en adelante deja la ventana en presentacion GDI.
  bool vkOk = true;
  // KESTREL_FORCEGDI=1: probar el camino sin Vulkan en una maquina que si lo tiene (solo
  // cuando el contexto no es el de GPU-RDP, que ya lo esta usando).
  if(!v.shared) {
    const char* fg = std::getenv("KESTREL_FORCEGDI");
    if(fg && std::strcmp(fg, "0") != 0) vkOk = false;
  }
#ifdef KESTREL_GPURDP
  if(!v.shared && volkInitialize() != VK_SUCCESS) {
    std::fprintf(stderr, "[video] volkInitialize failed\n"); vkOk = false;
  }
#endif
  // Create the instance BEFORE glfwInit: on this box glfwInit() poisons the AMD
  // driver so vkCreateInstance hangs. Hardcode the surface extensions GLFW needs.
  if(!v.shared && vkOk) {
#ifdef _WIN32
    std::vector<const char*> ext = { "VK_KHR_surface", "VK_KHR_win32_surface" };
#else
    // La superficie depende de la sesion (X11, Wayland, Metal): se piden todas las que el
    // cargador anuncie y GLFW usa la suya.
    std::vector<const char*> ext;
    bool portability = false;
    {
      u32 n = 0;
      vkEnumerateInstanceExtensionProperties(nullptr, &n, nullptr);
      std::vector<VkExtensionProperties> have(n);
      if(n) vkEnumerateInstanceExtensionProperties(nullptr, &n, have.data());
      static const char* const kWant[] = {
        "VK_KHR_surface", "VK_KHR_xcb_surface", "VK_KHR_xlib_surface", "VK_KHR_wayland_surface",
        "VK_EXT_metal_surface", "VK_KHR_portability_enumeration",
      };
      for(const char* w : kWant)
        for(const auto& e : have)
          if(!std::strcmp(e.extensionName, w)) {
            ext.push_back(w);
            if(!std::strcmp(w, "VK_KHR_portability_enumeration")) portability = true;
            break;
          }
    }
#endif
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    app.pApplicationName = "kestrel64"; app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = (u32)ext.size(); ici.ppEnabledExtensionNames = ext.data();
#ifndef _WIN32
    // MoltenVK no es Vulkan completo y el cargador lo esconde si no se pide a proposito.
    if(portability) ici.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
#endif
    if(vkCreateInstance(&ici, nullptr, &v.instance) != VK_SUCCESS) {
      std::fprintf(stderr, "[video] vkCreateInstance failed\n"); vkOk = false;
      v.instance = VK_NULL_HANDLE;
    }
#ifdef KESTREL_GPURDP
    else volkLoadInstance(v.instance);   // populate instance-level entry points
#endif
  }

  if(!glfwInit()) { std::fprintf(stderr, "[video] glfwInit failed\n"); return false; }

  glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
  // Tamano de ventana y pantalla completa. El framebuffer del guest sigue siendo
  // kSrcW x kSrcH: esto solo decide a que resolucion se PRESENTA (el blit de la cadena de
  // intercambio escala). KESTREL_WINSIZE=WxH manda; si no, KESTREL_WINSCALE=N da Nx sobre
  // 320x240. KESTREL_FULLSCREEN=1 usa el modo actual del monitor primario.
  u32 winW = kSrcW * kScale, winH = kSrcH * kScale;
  if(const char* sc = std::getenv("KESTREL_WINSCALE")) {
    u32 n = (u32)std::strtoul(sc, nullptr, 10);
    if(n >= 1 && n <= 16) { winW = kSrcW * n; winH = kSrcH * n; }
  }
  if(const char* ws = std::getenv("KESTREL_WINSIZE")) {
    unsigned w = 0, h = 0; char x = 0;
    if(std::sscanf(ws, "%u%c%u", &w, &x, &h) == 3 && (x == 'x' || x == 'X') && w >= 64 && h >= 64) {
      winW = (u32)w; winH = (u32)h;
    }
  }
  GLFWmonitor* mon = nullptr;
  if(const char* fs = std::getenv("KESTREL_FULLSCREEN")) if(fs[0] != '0') {
    mon = glfwGetPrimaryMonitor();
    if(mon) {
      // Sin cambiar el modo del monitor: se toma el que ya hay. Cambiarlo de verdad deja la
      // sesion del escritorio rota si el emulador se cae, y no compra nada porque la imagen
      // se escala igual en el blit de presentacion.
      if(const GLFWvidmode* vm = glfwGetVideoMode(mon)) {
        winW = (u32)vm->width; winH = (u32)vm->height;
        glfwWindowHint(GLFW_RED_BITS, vm->redBits);
        glfwWindowHint(GLFW_GREEN_BITS, vm->greenBits);
        glfwWindowHint(GLFW_BLUE_BITS, vm->blueBits);
        glfwWindowHint(GLFW_REFRESH_RATE, vm->refreshRate);
      }
    }
  }
  glfwWindowHint(GLFW_RESIZABLE, GLFW_FALSE);
  std::fprintf(stderr, "[video] ventana %ux%u%s\n", winW, winH, mon ? " (pantalla completa)" : "");
  v.fullscreen = mon != nullptr;
  v.win = glfwCreateWindow((int)winW, (int)winH, "kestrel64", mon, nullptr);
  if(!v.win) { std::fprintf(stderr, "[video] glfwCreateWindow failed\n"); return false; }

  auto toGdi = [&](const char* why) -> bool {
    v.presentable = false;
#ifndef _WIN32
    // Respaldo OpenGL. La ventana se creo sin API de cliente y eso no se cambia despues: se
    // rehace con contexto. Si tampoco hay OpenGL queda una ventana sin imagen, no un error.
    std::fprintf(stderr, "[video] %s: presentacion OpenGL (sin Vulkan)\n", why);
    if(v.surface && v.instance) vkDestroySurfaceKHR(v.instance, v.surface, nullptr);
    v.surface = VK_NULL_HANDLE;
    glfwDestroyWindow(v.win);
    v.win = ui::overlay::createGlWindow((int)winW, (int)winH, "kestrel64", mon);
    if(!v.win) { std::fprintf(stderr, "[video] sin OpenGL: no hay forma de abrir ventana\n"); return false; }
#else
    std::fprintf(stderr, "[video] %s: presentacion GDI (sin Vulkan)\n", why);
#endif
    v.gdi = true;
    glfwShowWindow(v.win);
    glfwFocusWindow(v.win);
    return true;
  };
  if(!vkOk) return toGdi("Vulkan no disponible");
  if(glfwCreateWindowSurface(v.instance, v.win, nullptr, &v.surface) != VK_SUCCESS) {
    v.surface = VK_NULL_HANDLE;
#ifdef _WIN32
    if(v.shared) { std::fprintf(stderr, "[video] surface creation failed\n"); return false; }
#endif
    return toGdi("surface creation failed");
  }
  // Give the window manager a beat to map/composite the window before we query
  // surface caps — some drivers return VK_ERROR_UNKNOWN on an un-composited surface.
  glfwShowWindow(v.win);
  // Y ademas al frente y con el foco del teclado. No es cosmetico: el teclado se lee con
  // `glfwGetKey`, que solo ve las teclas de la ventana ENFOCADA, asi que una ventana que se
  // abre detras (o delante pero sin foco) da un emulador que corre y no responde a nada --
  // exactamente el sintoma "le doy a ENTER y no pasa nada". Windows ademas bloquea que un
  // proceso robe el primer plano si no ha recibido entrada del usuario; por eso el lanzador
  // le cede el derecho con AllowSetForegroundWindow antes de arrancarlo, y aqui se pide.
  // `requestAttention` es el respaldo cuando el sistema deniega el foco: al menos parpadea
  // en la barra de tareas en vez de quedarse escondida en silencio.
  glfwFocusWindow(v.win);
  glfwRequestWindowAttention(v.win);
  for(int i = 0; i < 20; i++) { glfwPollEvents(); std::this_thread::sleep_for(std::chrono::milliseconds(10)); }

  if(v.shared) {
    // El dispositivo ya lo eligio GPU-RDP; aqui solo hay que verificar que su cola
    // grafica sepa presentar en esta superficie. Si no puede, se queda en compose-only.
    VkBool32 present = VK_FALSE;
    vkGetPhysicalDeviceSurfaceSupportKHR(v.phys, v.qfamily, v.surface, &present);
    if(!present) {
#ifndef _WIN32
      return toGdi("la cola de GPU-RDP no presenta en esta superficie");
#endif
      std::fprintf(stderr, "[video] shared queue cannot present here; compose-only\n");
      return true;
    }
  } else {
    u32 nphys = 0; vkEnumeratePhysicalDevices(v.instance, &nphys, nullptr);
    if(!nphys) return toGdi("no Vulkan devices");
    std::vector<VkPhysicalDevice> devs(nphys);
    vkEnumeratePhysicalDevices(v.instance, &nphys, devs.data());
    // Pick a device with a graphics+present queue family, preferring discrete GPUs.
    int bestScore = -1;
    for(auto pd : devs) {
      u32 nq = 0; vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, nullptr);
      std::vector<VkQueueFamilyProperties> qs(nq);
      vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qs.data());
      for(u32 i = 0; i < nq; i++) {
        VkBool32 present = VK_FALSE;
        vkGetPhysicalDeviceSurfaceSupportKHR(pd, i, v.surface, &present);
        if((qs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && present) {
          VkPhysicalDeviceProperties p; vkGetPhysicalDeviceProperties(pd, &p);
          int score = (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) ? 2 :
                      (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) ? 0 : 1;
          if(score > bestScore) { bestScore = score; v.phys = pd; v.qfamily = i; }
          break;
        }
      }
    }
    if(v.phys == VK_NULL_HANDLE) return toGdi("no graphics+present queue");
  }
  { VkPhysicalDeviceProperties p; vkGetPhysicalDeviceProperties(v.phys, &p);
    std::fprintf(stderr, "[video] Vulkan device: %s\n", p.deviceName); }

  if(!v.shared) {
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    qci.queueFamilyIndex = v.qfamily; qci.queueCount = 1; qci.pQueuePriorities = &prio;
    const char* devExt[2] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
    u32 nDevExt = 1;
    {
      // Obligatoria cuando el dispositivo la anuncia (MoltenVK); en los demas no existe.
      u32 n = 0;
      vkEnumerateDeviceExtensionProperties(v.phys, nullptr, &n, nullptr);
      std::vector<VkExtensionProperties> have(n);
      if(n) vkEnumerateDeviceExtensionProperties(v.phys, nullptr, &n, have.data());
      for(const auto& e : have)
        if(!std::strcmp(e.extensionName, "VK_KHR_portability_subset")) {
          devExt[nDevExt++] = "VK_KHR_portability_subset";
          break;
        }
    }
    VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = nDevExt; dci.ppEnabledExtensionNames = devExt;
    if(vkCreateDevice(v.phys, &dci, nullptr, &v.dev) != VK_SUCCESS) {
      v.dev = VK_NULL_HANDLE;
      return toGdi("vkCreateDevice failed");
    }
#ifdef KESTREL_GPURDP
    volkLoadDevice(v.dev);   // populate device-level entry points (swapchain etc.)
#endif
    vkGetDeviceQueue(v.dev, v.qfamily, 0, &v.queue);
  }

  // Swapchain may fail if there's no usable desktop surface (headless launch).
  // Keep the window+compose path alive (presentable stays false) instead of
  // aborting — dumps still work and a real session gets full presentation.
  v.presentable = createSwapchain(v);
#ifndef _WIN32
  if(!v.presentable) return toGdi("sin cadena de intercambio");
#endif
  if(!v.presentable) return true;   // compose-only; no per-frame present

  VkCommandPoolCreateInfo pci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
  pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  pci.queueFamilyIndex = v.qfamily;
  vkCreateCommandPool(v.dev, &pci, nullptr, &v.pool);
  VkCommandBufferAllocateInfo cbi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
  cbi.commandPool = v.pool; cbi.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cbi.commandBufferCount = 1;
  vkAllocateCommandBuffers(v.dev, &cbi, &v.cmd);
  VkSemaphoreCreateInfo sci = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
  vkCreateSemaphore(v.dev, &sci, nullptr, &v.semAcquire);
  vkCreateSemaphore(v.dev, &sci, nullptr, &v.semRender);
  VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
  vkCreateFence(v.dev, &fci, nullptr, &v.fence);

  v.fx = postfx::create(v.phys, v.dev);
  return createSrcImage(v, kSrcW, kSrcH);
}


auto presentFrame(Vk& v, const u32* px, u32 w, u32 h) -> void {
  // El cuadro del invitado cambia de tamano en caliente: VI_WIDTH y Y_SCALE los reescribe el
  // juego (menu 320x240 -> juego 640x480, demos a media altura), y el backend de GPU entrega
  // el scanout ya a la resolucion de salida del VI. La imagen fuente tiene que seguirlo o el
  // cuadro se recorta contra ella.
  if((w && w != v.srcW) || (h && h != v.srcH)) {
    { QueueGuard qg(v.shared); vkQueueWaitIdle(v.queue); }   // puede haber un blit en vuelo
    if(!createSrcImage(v, w, h)) return;
  }

  // Upload the frame into the mapped source image, honoring its row pitch.
  for(u32 y = 0; y < h && y < v.srcH; y++) {
    u8* dst = (u8*)v.srcMapped + y * v.srcRowPitch;
    std::memcpy(dst, px + y * w, std::min(w, v.srcW) * 4);
  }

  // La ventana pudo cambiar de tamano desde el frame anterior. El extent de la cadena es
  // el destino del blit, asi que si no se rehace la imagen sale del tamano equivocado.
  {
    int fbw = 0, fbh = 0;
    if(v.win) glfwGetFramebufferSize(v.win, &fbw, &fbh);
    if(fbw == 0 || fbh == 0) return;                       // minimizada: nada que presentar
    if(v.swap == VK_NULL_HANDLE || (u32)fbw != v.extent.width || (u32)fbh != v.extent.height)
      if(!recreateSwapchain(v)) return;
  }

  u32 idx = 0;
  VkResult acq = vkAcquireNextImageKHR(v.dev, v.swap, UINT64_MAX, v.semAcquire, VK_NULL_HANDLE, &idx);
  if(acq == VK_ERROR_OUT_OF_DATE_KHR) { recreateSwapchain(v); return; }   // rehacer y saltar el frame
  // Skip the frame on ANY non-success (resize, surface lost, headless caps). We
  // must not submit waiting on an unsignaled acquire semaphore, nor index a
  // stale swapchain — either would crash instead of gracefully dropping a frame.
  if(acq != VK_SUCCESS && acq != VK_SUBOPTIMAL_KHR) return;
  if(idx >= v.swapImages.size()) return;

  vkResetCommandBuffer(v.cmd, 0);
  VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  vkBeginCommandBuffer(v.cmd, &bi);

  VkImage swap = v.swapImages[idx];
  barrier(v.cmd, swap, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
          0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);

  // Destino centrado que conserva la relacion de aspecto del guest. Estirar a la ventana
  // entera deforma la imagen en cuanto la ventana deja de ser 4:3 (maximizar, pantalla
  // completa en un monitor ancho), que es lo que hacia antes.
  //
  // La relacion es 4:3 SIEMPRE, no la del framebuffer: el VI escala su ventana activa a la
  // salida de television pase lo que pase la resolucion de origen. Sacarla de srcW/srcH
  // estiraba las resoluciones no-4:3 (un framebuffer 320x120 con Y_SCALE a la mitad salia
  // aplastado al doble de ancho).
  //
  // La relacion sale de rt::aspectW/H (KESTREL_ASPECT, cambiable desde el menu): 4:3 de
  // fabrica, 16:9 para los juegos que dibujan anamorfico en su modo panoramico, y 0:0 =
  // estirar a la ventana entera para quien lo prefiera asi.
  const u32 ew = v.extent.width, eh = v.extent.height;
  int aw, ah;
  effAspect(aw, ah);
  u32 dw = ew, dh = eh;
  if(aw > 0 && ah > 0) {
    dh = (u32)((u64)ew * (u32)ah / (u32)aw);
    if(dh > eh) { dh = eh; dw = (u32)((u64)eh * (u32)aw / (u32)ah); }
  }
  const s32 dx = (s32)(ew - dw) / 2, dy = (s32)(eh - dh) / 2;

  // Las bandas laterales quedarian con basura del frame anterior: el blit solo cubre el
  // rectangulo util y la imagen del swapchain entra en UNDEFINED.
  if(dw != ew || dh != eh) {
    VkClearColorValue black = {};
    VkImageSubresourceRange rng = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    vkCmdClearColorImage(v.cmd, swap, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &rng);
  }

  // Filtro de presentacion (rt::videoFilter, en caliente). Los de compute dejan una imagen
  // ya del tamano del rectangulo util y aqui solo se copia 1:1 (el blit convierte RGBA16F al
  // formato de la cadena). Si la cadena falla, o el filtro es de blit, el blit de siempre.
  const int filt = rt::videoFilter.load(std::memory_order_relaxed);
  VkImage fxOut = VK_NULL_HANDLE;
  if(filt >= postfx::Sharp)
    fxOut = postfx::record(v.fx, v.cmd, v.srcImage, v.srcW, v.srcH, dw, dh, filt);

  VkImageBlit blit = {};
  blit.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
  blit.srcOffsets[1] = { (s32)v.srcW, (s32)v.srcH, 1 };
  blit.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
  blit.dstOffsets[0] = { dx, dy, 0 };
  blit.dstOffsets[1] = { dx + (s32)dw, dy + (s32)dh, 1 };
  if(fxOut) {
    blit.srcOffsets[1] = { (s32)dw, (s32)dh, 1 };
    vkCmdBlitImage(v.cmd, fxOut, VK_IMAGE_LAYOUT_GENERAL, swap,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
  } else {
    vkCmdBlitImage(v.cmd, v.srcImage, VK_IMAGE_LAYOUT_GENERAL, swap,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                   filt == postfx::Bilinear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
  }

  VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
  bool overlayDrawn = false;
#ifndef _WIN32
  // Con el menu a la vista el pase de dibujo deja ya la imagen en PRESENT_SRC.
  overlayDrawn = ui::overlay::recordVk(v.cmd, idx);
#endif
  if(!overlayDrawn)
    barrier(v.cmd, swap, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
            VK_ACCESS_TRANSFER_WRITE_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
  vkEndCommandBuffer(v.cmd);

  VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
  si.waitSemaphoreCount = 1; si.pWaitSemaphores = &v.semAcquire; si.pWaitDstStageMask = &waitStage;
  si.commandBufferCount = 1; si.pCommandBuffers = &v.cmd;
  si.signalSemaphoreCount = 1; si.pSignalSemaphores = &v.semRender;
  vkResetFences(v.dev, 1, &v.fence);
  {
    QueueGuard qg(v.shared);
    vkQueueSubmit(v.queue, 1, &si, v.fence);

    VkPresentInfoKHR pi = { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
    pi.waitSemaphoreCount = 1; pi.pWaitSemaphores = &v.semRender;
    pi.swapchainCount = 1; pi.pSwapchains = &v.swap; pi.pImageIndices = &idx;
    VkResult pr = vkQueuePresentKHR(v.queue, &pi);
    if(pr == VK_ERROR_OUT_OF_DATE_KHR || pr == VK_SUBOPTIMAL_KHR) v.needRecreate = true;
  }

  vkWaitForFences(v.dev, 1, &v.fence, VK_TRUE, UINT64_MAX);   // simple: one frame in flight
  postfx::frameDone(v.fx);

  // El present dijo que la cadena ya no vale (redimension a mitad de frame): se rehace aqui,
  // fuera del candado de cola y con el frame ya terminado.
  if(v.needRecreate) { v.needRecreate = false; if(!v.gdi) recreateSwapchain(v); }
}

auto destroyVulkan(Vk& v) -> void {
#ifndef _WIN32
  if(v.dev) { QueueGuard qg(v.shared); vkDeviceWaitIdle(v.dev); }
  ui::overlay::shutdown();   // antes que el dispositivo y la ventana de los que cuelga
#endif
  if(v.gdi && !v.dev) {   // nunca hubo dispositivo: no tocar mas vk* de las justas
    if(v.surface && v.instance) vkDestroySurfaceKHR(v.instance, v.surface, nullptr);
    if(v.instance && !v.shared) vkDestroyInstance(v.instance, nullptr);
    if(v.win) glfwDestroyWindow(v.win);
    glfwTerminate();
    return;
  }
  if(v.dev) { QueueGuard qg(v.shared); vkDeviceWaitIdle(v.dev); }
  if(v.fence) vkDestroyFence(v.dev, v.fence, nullptr);
  if(v.semRender) vkDestroySemaphore(v.dev, v.semRender, nullptr);
  if(v.semAcquire) vkDestroySemaphore(v.dev, v.semAcquire, nullptr);
  if(v.pool) vkDestroyCommandPool(v.dev, v.pool, nullptr);
  postfx::destroy(v.fx);
  v.fx = nullptr;
  destroySrcImage(v);
  if(v.swap) vkDestroySwapchainKHR(v.dev, v.swap, nullptr);
  // El dispositivo y la instancia prestados son de GPU-RDP: los destruye el.
  // La superficie si es nuestra aunque la instancia no lo sea.
  if(v.dev && !v.shared) vkDestroyDevice(v.dev, nullptr);
  if(v.surface) vkDestroySurfaceKHR(v.instance, v.surface, nullptr);
  if(v.instance && !v.shared) vkDestroyInstance(v.instance, nullptr);
  if(v.win) glfwDestroyWindow(v.win);
  glfwTerminate();
}

// Presentacion GDI (sin Vulkan): mismo rectangulo util que el blit de Vulkan (relacion de
// aspecto de rt::aspectW/H, centrado, bandas negras), escalado nearest por StretchDIBits.
// Los filtros de imagen no aplican: son pases compute de Vulkan.
auto presentGdi(Vk& v, const u32* px, u32 w, u32 h) -> void {
#ifdef _WIN32
  if(!w || !h) return;
  HWND hw = glfwGetWin32Window(v.win);
  RECT rc; GetClientRect(hw, &rc);
  const u32 ew = (u32)(rc.right - rc.left), eh = (u32)(rc.bottom - rc.top);
  if(!ew || !eh) return;
  int aw, ah;
  effAspect(aw, ah);
  u32 dw = ew, dh = eh;
  if(aw > 0 && ah > 0) {
    dh = (u32)((u64)ew * (u32)ah / (u32)aw);
    if(dh > eh) { dh = eh; dw = (u32)((u64)eh * (u32)aw / (u32)ah); }
  }
  const int dx = (int)(ew - dw) / 2, dy = (int)(eh - dh) / 2;
  // El cuadro es R8G8B8A8 en memoria; un DIB de 32 bits quiere B,G,R,X.
  static std::vector<u32> bgra;
  bgra.resize((usize)w * h);
  for(usize i = 0; i < bgra.size(); i++) {
    const u32 c = px[i];
    bgra[i] = (c & 0xff00ff00u) | ((c & 0xffu) << 16) | ((c >> 16) & 0xffu);
  }
  BITMAPINFO bi = {};
  bi.bmiHeader.biSize = sizeof bi.bmiHeader;
  bi.bmiHeader.biWidth = (LONG)w;
  bi.bmiHeader.biHeight = -(LONG)h;   // de arriba abajo
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;
  HDC dc = GetDC(hw);
  if(dw != ew || dh != eh) {
    HBRUSH k = (HBRUSH)GetStockObject(BLACK_BRUSH);
    RECT r1 = {0, 0, (LONG)ew, (LONG)dy}, r2 = {0, (LONG)(dy + dh), (LONG)ew, (LONG)eh};
    RECT r3 = {0, 0, (LONG)dx, (LONG)eh}, r4 = {(LONG)(dx + dw), 0, (LONG)ew, (LONG)eh};
    FillRect(dc, &r1, k); FillRect(dc, &r2, k); FillRect(dc, &r3, k); FillRect(dc, &r4, k);
  }
  SetStretchBltMode(dc, COLORONCOLOR);
  StretchDIBits(dc, dx, dy, (int)dw, (int)dh, 0, 0, (int)w, (int)h, bgra.data(), &bi,
                DIB_RGB_COLORS, SRCCOPY);
  ReleaseDC(hw, dc);
#else
  int ew = 0, eh = 0;
  glfwGetFramebufferSize(v.win, &ew, &eh);
  if(!w || !h || ew <= 0 || eh <= 0) return;
  int aw, ah;
  effAspect(aw, ah);
  int dw = ew, dh = eh;
  if(aw > 0 && ah > 0) {
    dh = (int)((s64)ew * ah / aw);
    if(dh > eh) { dh = eh; dw = (int)((s64)eh * aw / ah); }
  }
  ui::overlay::presentGl(px, w, h, (ew - dw) / 2, (eh - dh) / 2, dw, dh,
                         rt::videoFilter.load(std::memory_order_relaxed) == postfx::Bilinear);
#endif
}

// Write a 24-bit BMP from an R8G8B8A8 frame — headless verification of the pixels.
auto dumpBmp(const char* path, u32 w, u32 h, const u32* px) -> void {
  u32 rowBytes = (w * 3 + 3) & ~3u, imgSize = rowBytes * h, fileSize = 54 + imgSize;
  std::vector<u8> f(fileSize, 0);
  auto put16 = [&](u32 o, u16 val){ f[o]=val; f[o+1]=val>>8; };
  auto put32 = [&](u32 o, u32 val){ f[o]=val; f[o+1]=val>>8; f[o+2]=val>>16; f[o+3]=val>>24; };
  f[0]='B'; f[1]='M'; put32(2,fileSize); put32(10,54);
  put32(14,40); put32(18,w); put32(22,(u32)-(s32)h); put16(26,1); put16(28,24); put32(34,imgSize);
  for(u32 y = 0; y < h; y++) for(u32 x = 0; x < w; x++) {
    u32 c = px[y * w + x];                 // bytes R,G,B,A
    u32 o = 54 + y * rowBytes + x * 3;
    f[o] = (c >> 16) & 0xff; f[o+1] = (c >> 8) & 0xff; f[o+2] = c & 0xff;   // BMP wants B,G,R
  }
  if(FILE* fp = std::fopen(path, "wb")) { std::fwrite(f.data(), 1, f.size(), fp); std::fclose(fp);
    std::fprintf(stderr, "[video] dumped frame -> %s\n", path); }
}

// --- HUD: tiny 5x7 bitmap font for the speed-gauge footer --------------------
// Each glyph is 7 rows; the low 5 bits of each byte are the pixels (bit4=left).
// Only the characters the footer needs are defined; everything else prints blank.
struct Glyph { char c; u8 rows[7]; };
constexpr Glyph kFont[] = {
  {'0',{0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}}, {'1',{0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}},
  {'2',{0x0E,0x11,0x01,0x02,0x04,0x08,0x1F}}, {'3',{0x1F,0x02,0x04,0x02,0x01,0x11,0x0E}},
  {'4',{0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}}, {'5',{0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E}},
  {'6',{0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}}, {'7',{0x1F,0x01,0x02,0x04,0x08,0x08,0x08}},
  {'8',{0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}}, {'9',{0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C}},
  {'C',{0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}}, {'P',{0x1E,0x11,0x11,0x1E,0x10,0x10,0x10}},
  {'U',{0x11,0x11,0x11,0x11,0x11,0x11,0x0E}}, {'R',{0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}},
  {'S',{0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}}, {'D',{0x1E,0x11,0x11,0x11,0x11,0x11,0x1E}},
  {'A',{0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}}, {'M',{0x11,0x1B,0x15,0x15,0x11,0x11,0x11}},
  {'V',{0x11,0x11,0x11,0x11,0x11,0x0A,0x04}}, {'I',{0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}},
  {'F',{0x1F,0x10,0x10,0x1E,0x10,0x10,0x10}}, {'%',{0x18,0x19,0x02,0x04,0x08,0x13,0x03}},
  {':',{0x00,0x04,0x04,0x00,0x04,0x04,0x00}}, {'.',{0x00,0x00,0x00,0x00,0x00,0x0C,0x0C}},
};
auto glyphFor(char c) -> const u8* {
  for(auto& g : kFont) if(g.c == c) return g.rows;
  return nullptr;   // undefined char (incl. space) → blank advance
}

// Blit `s` into `frame` at (x0,y0), color `rgba`, 5x7 glyphs, 1px gap. Bounds-safe.
// `sx`/`sy` son la escala del glifo en pixeles de ORIGEN, y van por separado a proposito: el
// cuadro se presenta siempre en 4:3, asi que un framebuffer de 640 columnas mete dos pixeles
// de origen en cada pixel horizontal de television. Escalando cada eje por su propio factor el
// texto sale del mismo tamano en pantalla mida lo que mida el framebuffer.
auto drawText(u32* frame, u32 w, u32 h, int x0, int y0, const char* s, u32 rgba,
              int sx = 1, int sy = 1) -> void {
  if(sx < 1) sx = 1;
  if(sy < 1) sy = 1;
  int x = x0;
  for(; *s; s++, x += 6 * sx) {
    const u8* g = glyphFor(*s);
    if(!g) continue;
    for(int ry = 0; ry < 7 * sy; ry++) {
      int py = y0 + ry; if(py < 0 || (u32)py >= h) continue;
      for(int rx = 0; rx < 5 * sx; rx++) {
        if(!(g[ry / sy] & (0x10 >> (rx / sx)))) continue;
        int px = x + rx; if(px < 0 || (u32)px >= w) continue;
        frame[(u32)py * w + (u32)px] = rgba;
      }
    }
  }
}

// Paint the speed-gauge footer over the bottom rows of the composed frame.
auto drawHud(u32* frame, u32 w, u32 h, double cpu, double rsp, double ram) -> void {
  if(h < 12 || w < 40) return;
  // La barra se mide en pixeles de origen, y el origen ya no es siempre 320x240: se escala
  // por el tamano del framebuffer para ocupar lo mismo en pantalla en cualquier resolucion.
  const int sx = (int)(w / kSrcW) > 0 ? (int)(w / kSrcW) : 1;
  const int sy = (int)(h / kSrcH) > 0 ? (int)(h / kSrcH) : 1;
  const u32 kBand = 10 * (u32)sy;             // footer height in source pixels
  if(h <= kBand) return;
  u32 y0 = h - kBand;
  for(u32 y = y0; y < h; y++)                // dark translucent-looking bar (solid)
    for(u32 x = 0; x < w; x++) frame[y * w + x] = 0xff141414u;
  auto clampi = [](double v) -> int { if(v < 0) return 0; if(v > 999) return 999; return (int)(v + 0.5); };
  char buf[64];
  std::snprintf(buf, sizeof buf, "CPU%d%% RSP%d%% RAM%d%%",
                clampi(cpu), clampi(rsp), clampi(ram));
  drawText(frame, w, h, 3 * sx, (int)y0 + sy, buf, 0xffffffffu, sx, sy);   // white on the bar
}


// ---------------------------------------------------------------- mapeo del mando
// El lanzador escribe un fichero de asignaciones y lo pasa en KESTREL_PAD1. Cada linea es
//   <CONTROL> <TECLA|-> <BOTON_GAMEPAD|->
// con los nombres de GLFW sin el prefijo (X, SPACE, LEFT, KP_0, A, DPAD_UP, ...). Sin
// fichero no se carga nada y el camino de teclado/gamepad es exactamente el de siempre:
// esto no puede cambiar el comportamiento de una ejecucion que no lo use.
struct PadMap {
  // Orden fijo: los 14 botones del joybus y las 4 direcciones del stick.
  static constexpr int kN = 18;
  int  key[kN];
  int  gpb[kN];
  // Que controles trae REDEFINIDOS el fichero. El mapa del lanzador se SUPERPONE al de
  // fabrica en vez de sustituirlo: antes bastaba con que una sola linea del fichero
  // parsease (`loaded = n > 0`) para que el teclado de fabrica entero dejase de existir, y
  // un mapa parcial -- o con un nombre de tecla que no esta en la tabla -- dejaba el
  // emulador sin START sin decir una palabra. Ahora lo que el fichero no nombra sigue
  // valiendo, y una linea con "-" desasigna a proposito.
  bool setKey[kN] = {};
  bool setGp[kN]  = {};
  PadMap();
};

struct NamedKey { const char* n; int v; };

static auto lookupKey(const char* n) -> int {
  static const NamedKey tbl[] = {
    {"SPACE", GLFW_KEY_SPACE}, {"APOSTROPHE", GLFW_KEY_APOSTROPHE}, {"COMMA", GLFW_KEY_COMMA},
    {"MINUS", GLFW_KEY_MINUS}, {"PERIOD", GLFW_KEY_PERIOD}, {"SLASH", GLFW_KEY_SLASH},
    {"SEMICOLON", GLFW_KEY_SEMICOLON}, {"EQUAL", GLFW_KEY_EQUAL},
    {"LEFT_BRACKET", GLFW_KEY_LEFT_BRACKET}, {"BACKSLASH", GLFW_KEY_BACKSLASH},
    {"RIGHT_BRACKET", GLFW_KEY_RIGHT_BRACKET}, {"GRAVE_ACCENT", GLFW_KEY_GRAVE_ACCENT},
    {"ESCAPE", GLFW_KEY_ESCAPE}, {"ENTER", GLFW_KEY_ENTER}, {"TAB", GLFW_KEY_TAB},
    {"BACKSPACE", GLFW_KEY_BACKSPACE}, {"INSERT", GLFW_KEY_INSERT}, {"DELETE", GLFW_KEY_DELETE},
    {"RIGHT", GLFW_KEY_RIGHT}, {"LEFT", GLFW_KEY_LEFT}, {"DOWN", GLFW_KEY_DOWN},
    {"UP", GLFW_KEY_UP}, {"PAGE_UP", GLFW_KEY_PAGE_UP}, {"PAGE_DOWN", GLFW_KEY_PAGE_DOWN},
    {"HOME", GLFW_KEY_HOME}, {"END", GLFW_KEY_END},
    {"LEFT_SHIFT", GLFW_KEY_LEFT_SHIFT}, {"LEFT_CONTROL", GLFW_KEY_LEFT_CONTROL},
    {"LEFT_ALT", GLFW_KEY_LEFT_ALT}, {"RIGHT_SHIFT", GLFW_KEY_RIGHT_SHIFT},
    {"RIGHT_CONTROL", GLFW_KEY_RIGHT_CONTROL}, {"RIGHT_ALT", GLFW_KEY_RIGHT_ALT},
    {"KP_ENTER", GLFW_KEY_KP_ENTER},
  };
  if(!n || !*n) return -1;
  usize len = std::strlen(n);
  if(len == 1) {
    char c = n[0];
    if(c >= 'A' && c <= 'Z') return GLFW_KEY_A + (c - 'A');
    if(c >= 'a' && c <= 'z') return GLFW_KEY_A + (c - 'a');
    if(c >= '0' && c <= '9') return GLFW_KEY_0 + (c - '0');
  }
  if(len == 4 && !std::strncmp(n, "KP_", 3) && n[3] >= '0' && n[3] <= '9')
    return GLFW_KEY_KP_0 + (n[3] - '0');
  if(n[0] == 'F' && len >= 2 && n[1] >= '1' && n[1] <= '9') {
    int f = std::atoi(n + 1);
    if(f >= 1 && f <= 25) return GLFW_KEY_F1 + (f - 1);
  }
  for(const auto& e : tbl) if(!std::strcmp(e.n, n)) return e.v;
  return -1;
}

static auto lookupGamepad(const char* n) -> int {
  static const NamedKey tbl[] = {
    {"A", GLFW_GAMEPAD_BUTTON_A}, {"B", GLFW_GAMEPAD_BUTTON_B},
    {"X", GLFW_GAMEPAD_BUTTON_X}, {"Y", GLFW_GAMEPAD_BUTTON_Y},
    {"LEFT_BUMPER", GLFW_GAMEPAD_BUTTON_LEFT_BUMPER},
    {"RIGHT_BUMPER", GLFW_GAMEPAD_BUTTON_RIGHT_BUMPER},
    {"BACK", GLFW_GAMEPAD_BUTTON_BACK}, {"START", GLFW_GAMEPAD_BUTTON_START},
    {"GUIDE", GLFW_GAMEPAD_BUTTON_GUIDE},
    {"LEFT_THUMB", GLFW_GAMEPAD_BUTTON_LEFT_THUMB},
    {"RIGHT_THUMB", GLFW_GAMEPAD_BUTTON_RIGHT_THUMB},
    {"DPAD_UP", GLFW_GAMEPAD_BUTTON_DPAD_UP}, {"DPAD_RIGHT", GLFW_GAMEPAD_BUTTON_DPAD_RIGHT},
    {"DPAD_DOWN", GLFW_GAMEPAD_BUTTON_DPAD_DOWN}, {"DPAD_LEFT", GLFW_GAMEPAD_BUTTON_DPAD_LEFT},
    // Los gatillos son ejes, no botones: se marcan con codigos negativos propios y el
    // lector los resuelve contra gp.axes.
    {"LEFT_TRIGGER", -2}, {"RIGHT_TRIGGER", -3},
  };
  if(!n || !*n) return -1;
  for(const auto& e : tbl) if(!std::strcmp(e.n, n)) return e.v;
  return -1;
}

// Indices del mapa. Los 14 primeros llevan su bit del joybus; los 4 ultimos son el stick.
static const char* kPadIds[PadMap::kN] = {
  "A", "B", "Z", "START", "DU", "DD", "DL", "DR", "L", "R", "CU", "CD", "CL", "CR",
  "SX+", "SX-", "SY+", "SY-",
};
static const u32 kPadBits[14] = {
  0x8000, 0x4000, 0x2000, 0x1000, 0x0800, 0x0400, 0x0200, 0x0100,
  0x0020, 0x0010, 0x0008, 0x0004, 0x0002, 0x0001,
};

// Puerta OCTOGONAL del stick de la N64. El tope del stick es fisico y no es un cuadrado:
// el anillo tiene ocho lados, con unos +-85 en los cuatro ejes y solo +-69 en las cuatro
// diagonales. Un mando moderno de recorrido cuadrado entrega la esquina entera, y escalarla
// por ejes da (85,85): modulo 120, un valor que la consola NO PUEDE producir. Los juegos
// que sacan la velocidad del modulo del stick (Mario, DK64, Zelda) correrian en diagonal
// mas rapido de lo que jamas corrieron en hardware.
// El recorte se hace a lo largo del rayo, que es lo que hace el anillo de plastico: la
// DIRECCION que pide el jugador se respeta, solo se acorta el alcance.
// Borde del octante entre (C,0) y (D,D): u + v*(C-D)/D = C, con u=max(|x|,|y|), v=min.
static auto padOctagon(float& x, float& y) -> void {
  const float C = 85.0f, D = 69.0f, k = (C - D) / D;
  float ax = std::fabs(x), ay = std::fabs(y);
  float u = ax > ay ? ax : ay, v = ax > ay ? ay : ax;
  float lim = u + v * k;
  if(lim > C) { float s = C / lim; x *= s; y *= s; }
}

// El mapa se relee cuando `rt::padGen` cambia: el menu de la ventana escribe el fichero y
// sube la generacion, y el mando queda reasignado sin salir del juego.
// Teclado y mando de fabrica, en el orden de kPadIds. Es la misma tabla que ensena el
// lanzador (tools/launcher/options.py: PAD_BUTTONS/PAD_AXES); si cambia una, cambia la otra.
PadMap::PadMap() {
  static const struct { int key; int gpb; } kFactory[kN] = {
    {GLFW_KEY_X,     GLFW_GAMEPAD_BUTTON_A},             // A
    {GLFW_KEY_C,     GLFW_GAMEPAD_BUTTON_B},             // B
    {GLFW_KEY_SPACE, GLFW_GAMEPAD_BUTTON_X},             // Z
    {GLFW_KEY_ENTER, GLFW_GAMEPAD_BUTTON_START},         // START
    {GLFW_KEY_UP,    GLFW_GAMEPAD_BUTTON_DPAD_UP},
    {GLFW_KEY_DOWN,  GLFW_GAMEPAD_BUTTON_DPAD_DOWN},
    {GLFW_KEY_LEFT,  GLFW_GAMEPAD_BUTTON_DPAD_LEFT},
    {GLFW_KEY_RIGHT, GLFW_GAMEPAD_BUTTON_DPAD_RIGHT},
    {GLFW_KEY_Q,     GLFW_GAMEPAD_BUTTON_LEFT_BUMPER},   // L
    {GLFW_KEY_E,     GLFW_GAMEPAD_BUTTON_RIGHT_BUMPER},  // R
    {GLFW_KEY_I,     -1},                                // C-arriba (el stick derecho aparte)
    {GLFW_KEY_K,     -1},                                // C-abajo
    {GLFW_KEY_J,     -1},                                // C-izquierda
    {GLFW_KEY_L,     -1},                                // C-derecha
    {GLFW_KEY_D,     -1},                                // stick +X
    {GLFW_KEY_A,     -1},                                // stick -X
    {GLFW_KEY_W,     -1},                                // stick +Y
    {GLFW_KEY_S,     -1},                                // stick -Y
  };
  for(int i = 0; i < kN; i++) { key[i] = kFactory[i].key; gpb[i] = kFactory[i].gpb; }
}

static auto loadPadMapFile(PadMap& m, const char* path) -> void;

// Un mapa por conector. El fichero de cada uno se nombra con KESTREL_PAD1..KESTREL_PAD4 y
// todos se releen a la vez cuando sube la generacion, porque el dialogo escribe los cuatro.
static auto loadPadMap(int pad) -> const PadMap& {
  static PadMap m[4];
  static u32 seen = 0xffffffffu;
  u32 gen = rt::padGen.load(std::memory_order_acquire);
  if(seen != gen) {
    seen = gen;
    for(int p = 0; p < 4; p++) {
      m[p] = PadMap();
      char var[16];
      std::snprintf(var, sizeof var, "KESTREL_PAD%d", p + 1);
      loadPadMapFile(m[p], std::getenv(var));
    }
  }
  return m[pad];
}

// Superpone un fichero de mapeo sobre un mapa que ya trae los valores de fabrica.
static auto loadPadMapFile(PadMap& m, const char* path) -> void {
  if(!path || !*path) return;
  std::FILE* f = std::fopen(path, "r");
  if(!f) { std::fprintf(stderr, "[input] no se pudo abrir %s\n", path); return; }
  char line[256];
  int n = 0;
  while(std::fgets(line, sizeof line, f)) {
    char id[64] = {0}, k[64] = {0}, g[64] = {0};
    if(std::sscanf(line, "%63s %63s %63s", id, k, g) < 2) continue;
    for(int i = 0; i < PadMap::kN; i++) {
      if(std::strcmp(kPadIds[i], id)) continue;
      m.key[i] = lookupKey(std::strcmp(k, "-") ? k : nullptr);
      m.setKey[i] = true;
      // El lanzador escribe el mapa ENTERO, de fabrica incluido: una linea que repite el
      // valor de fabrica no es una redefinicion y no apaga los alias del mando (stick
      // derecho -> C, Y/gatillo derecho -> R, BACK -> START). Solo un cambio real los quita.
      if(*g) {
        int gv = lookupGamepad(std::strcmp(g, "-") ? g : nullptr);
        if(gv != m.gpb[i]) { m.gpb[i] = gv; m.setGp[i] = true; }
      }
      n++;
      break;
    }
  }
  std::fclose(f);
  std::fprintf(stderr, "[input] mapa de mando: %d controles desde %s (el resto, de fabrica)\n",
               n, path);
}


// --------------------------------------------------------- mandos fisicos de Windows
// GLFW solo se puede consultar desde el hilo que hace el present, asi que la lista de
// mandos enchufados se publica en rt:: para que el dialogo la lea sin tocar GLFW.
static auto publishJoysticks() -> void {
  static double next = 0.0;
  double now = glfwGetTime();
  if(now < next) return;   // enumerar los 16 huecos cada frame no aporta nada
  next = now + 0.5;

  std::string name[rt::kMaxJoy];
  for(int j = 0; j < rt::kMaxJoy; j++) {
    if(!glfwJoystickPresent(j)) continue;
    const char* n = glfwJoystickIsGamepad(j) ? glfwGetGamepadName(j) : glfwGetJoystickName(j);
    name[j] = n ? n : "Mando";
  }
  {
    std::lock_guard<std::mutex> lk(rt::joyMx);
    bool changed = false;
    for(int j = 0; j < rt::kMaxJoy; j++)
      if(rt::joyName[j] != name[j]) { rt::joyName[j] = name[j]; changed = true; }
    if(changed) rt::joyGen.fetch_add(1, std::memory_order_release);
  }

  // El perfil guarda el aparato de cada conector por NOMBRE, no por indice: Windows
  // renumera los mandos al enchufar y desenchufar, y un indice guardado acabaria apuntando
  // a otro jugador. El nombre se resuelve aqui, y se sigue intentando en cada barrido: un
  // mando que se enchufa a mitad de partida entra solo en su conector.
  static bool want[4] = {};
  static std::string wantName[4];
  static bool init = false;
  if(!init) {
    init = true;
    for(int p = 0; p < 4; p++) {
      char var[20];
      std::snprintf(var, sizeof var, "KESTREL_PADDEV%d", p + 1);
      const char* d = std::getenv(var);
      if(!d || !*d) continue;
      if(!std::strcmp(d, "auto")) { rt::padDev[p].store(-2, std::memory_order_relaxed); continue; }
      if(!std::strcmp(d, "kb"))   { rt::padDev[p].store(-1, std::memory_order_relaxed); continue; }
      want[p] = true;
      wantName[p] = d;
    }
  }
  for(int p = 0; p < 4; p++) {
    if(!want[p]) continue;
    int found = -3;
    for(int j = 0; j < rt::kMaxJoy; j++) if(name[j] == wantName[p]) { found = j; break; }
    rt::padDev[p].store(found, std::memory_order_relaxed);
  }
}

// Primer mando utilizable. Es lo que usa el modo automatico del conector 1, que es el
// comportamiento historico: teclado y el mando que haya, los dos a la vez.
static auto firstGamepad() -> int {
  for(int j = 0; j < rt::kMaxJoy; j++) if(glfwJoystickIsGamepad(j)) return j;
  return -1;
}

#if defined(_WIN32)
// GLFW no tiene API de vibracion: en Windows el motor va por XInput. Se carga a mano
// porque enlazar xinput obliga a arrastrar el SDK y hay tres nombres de DLL segun el
// sistema. Sin ninguna de las tres, el Rumble Pak sigue existiendo para el juego (el
// joybus responde igual), simplemente no se nota en la mano.
struct XInputVibration { u16 left, right; };
using XInputSetState_t = u32 (__stdcall*)(u32, XInputVibration*);

static auto xinputSetState() -> XInputSetState_t {
  static XInputSetState_t fn = [] {
    static const char* kDlls[] = {"xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll"};
    for(const char* d : kDlls) {
      HMODULE h = LoadLibraryA(d);
      if(!h) continue;
      auto f = (XInputSetState_t)(void*)GetProcAddress(h, "XInputSetState");
      if(f) return f;
    }
    return (XInputSetState_t)nullptr;
  }();
  return fn;
}

static auto setRumble(int joy, bool on) -> void {
  if(joy < 0) return;
  // GLFW no dice a que hueco de XInput corresponde un joystick. Los mandos XInput son los
  // primeros que enumera Windows, asi que el n-esimo gamepad de GLFW es el hueco n de
  // XInput; con mandos DirectInput mezclados puede fallar, pero solo se pierde la
  // vibracion, nunca la entrada.
  int slot = 0;
  for(int j = 0; j < joy; j++) if(glfwJoystickIsGamepad(j)) slot++;
  if(slot > 3) return;

  static bool last[4] = {};
  if(last[slot] == on) return;   // XInputSetState es una llamada por USB: solo en el flanco
  last[slot] = on;
  if(auto f = xinputSetState()) {
    XInputVibration v = {on ? (u16)0xffff : (u16)0, on ? (u16)0xffff : (u16)0};
    f((u32)slot, &v);
  }
}
#else
// GLFW no expone la vibracion y fuera de Windows no hay una via comun (evdev, IOKit...).
static auto setRumble(int, bool) -> void {}
#endif

}  // namespace

// Bring up Vulkan/GLFW on the calling (main) thread. MUST run before the CPU
// worker starts: on this box a CPU-bound sibling thread stalls the driver's
// instance/device bring-up indefinitely, so we serialize — init first, worker
// after. Steady-state presentation coexists with the busy worker fine.
auto Presenter::open() -> bool {
  std::setvbuf(stderr, nullptr, _IONBF, 0);   // unbuffered: never lose a diag on kill
  vk = new Vk();
  if(!initVulkan(*vk)) { destroyVulkan(*vk); delete vk; vk = nullptr; return false; }
  if(vk->win) glfwSetWindowTitle(vk->win, windowTitle.c_str());   // ROM name in the titlebar
#ifdef _WIN32
  // La ventana de juego ES la aplicacion: barra de menu con el catalogo entero de opciones
  // (resolucion, mando, audio...), el mismo que ensena el lanzador. Lo que se puede cambiar
  // en caliente va por core/runtime.hpp; lo demas se guarda y el emulador se relanza solo.
  if(vk->win) {
    ui::Hooks hk;
    hk.paused = menuPaused;
    hk.shutdown = shutdown;
    hk.stSave = stSave;
    hk.stLoad = stLoad;
    hk.stSlot = stSlot;
    hk.rom = menuRom;
    hk.resizeForMenu = !vk->fullscreen;
    ui::attach(glfwGetWin32Window(vk->win), hk);
    vk->needRecreate = true;   // la barra ha encogido el area de cliente
  }
#else
  // El mismo menu, dibujado encima de la imagen (src/ui/menu_imgui.cpp).
  if(vk->win) {
    ui::Hooks hk;
    hk.paused = menuPaused;
    hk.shutdown = shutdown;
    hk.stSave = stSave;
    hk.stLoad = stLoad;
    hk.stSlot = stSlot;
    hk.rom = menuRom;
    ui::attach(vk->win, hk);
    if(vk->gdi) ui::overlay::initGl(vk->win);
    else if(vk->presentable &&
            ui::overlay::initVk(vk->win, {vk->instance, vk->phys, vk->dev, vk->qfamily, vk->queue, vk->shared}))
      ui::overlay::attachSwapchain(vk->swapFormat, vk->swapImages, vk->extent);
  }
#endif
#ifdef _WIN32
  if(vk->gdi) std::fprintf(stderr, "[video] presentador GDI\n");
#else
  if(vk->gdi) std::fprintf(stderr, "[video] presentador OpenGL\n");
#endif
  else std::fprintf(stderr, "[video] Vulkan presenter up (%ux%u -> %ux%u)\n",
                    vk->srcW, vk->srcH, vk->extent.width, vk->extent.height);
  return true;
}

// Compose one N64 frame from RDRAM and present it. Returns false when the window
// has been closed (caller should shut down). Rate-limited to ~60 Hz internally.
auto Presenter::pumpFrame() -> bool {
  Vk& v = *vk;
  if(glfwWindowShouldClose(v.win)) return false;
  glfwPollEvents();

  // --- cambios de ventana pedidos desde el menu -------------------------------
  // Escala, tamano exacto y pantalla completa se aplican aqui, en el hilo que es dueno de la
  // ventana (GLFW no admite tocarla desde otro), y despues se rehace la cadena de
  // intercambio porque su extension ya no cuadra con la superficie.
  if(rt::winReq.exchange(0, std::memory_order_acquire)) {
    int full = rt::winFull.exchange(-1, std::memory_order_relaxed);
    int w = rt::winW.load(std::memory_order_relaxed);
    int h = rt::winH.load(std::memory_order_relaxed);
    if(full == 1) {
      if(GLFWmonitor* mon = glfwGetPrimaryMonitor())
        if(const GLFWvidmode* vm = glfwGetVideoMode(mon))
          glfwSetWindowMonitor(v.win, mon, 0, 0, vm->width, vm->height, vm->refreshRate);
    } else if(full == 0) {
      if(w < 64 || h < 64) { w = (int)kSrcW * kScale; h = (int)kSrcH * kScale; }
      // Al volver de pantalla completa hay que dar posicion: se centra en el monitor.
      int px = 60, py = 60;
      if(GLFWmonitor* mon = glfwGetPrimaryMonitor())
        if(const GLFWvidmode* vm = glfwGetVideoMode(mon)) {
          px = (vm->width - w) / 2; py = (vm->height - h) / 2;
          if(px < 0) px = 0;
          if(py < 0) py = 0;
        }
      glfwSetWindowMonitor(v.win, nullptr, px, py, w, h, 0);
    } else if(w >= 64 && h >= 64) {
      glfwSetWindowSize(v.win, w, h);
    }
    v.needRecreate = true;
  }
  if(v.needRecreate) { v.needRecreate = false; if(!v.gdi) recreateSwapchain(v); }

  // Con un dialogo del menu delante, el teclado es suyo: escribir una ruta no puede mover al
  // jugador ni cargar un estado. En Windows los dialogos son ventanas aparte y basta el foco.
  auto keyDown = [&](int key) -> bool {
#ifndef _WIN32
    if(ui::overlay::wantsKeyboard()) return false;
#endif
    return glfwGetKey(v.win, key) == GLFW_PRESS;
  };

  // --- teclas de estado guardado ---------------------------------------------
  // F5 guarda, F7 carga, F6 pasa a la siguiente ranura (0..9). Por FLANCO: glfwGetKey
  // sondea, y mantener F5 medio segundo son treinta peticiones de guardado.
  if(stSave && stLoad && stSlot) {
    const int keys[3] = {GLFW_KEY_F5, GLFW_KEY_F7, GLFW_KEY_F6};
    bool now[3];
    for(int i = 0; i < 3; i++) now[i] = keyDown(keys[i]);
    int slot = stSlot->load(std::memory_order_relaxed);
    if(now[0] && !stPrev[0]) stSave->store(slot, std::memory_order_release);
    if(now[1] && !stPrev[1]) stLoad->store(slot, std::memory_order_release);
    if(now[2] && !stPrev[2]) {
      slot = (slot + 1) % 10;
      stSlot->store(slot, std::memory_order_relaxed);
      std::printf("[state] ranura %d\n", slot);
      std::fflush(stdout);
    }
    for(int i = 0; i < 3; i++) stPrev[i] = now[i];
  }

  // --- avance por fotogramas --------------------------------------------------
  // P pausa/reanuda, F avanza UN campo de video con la pausa puesta (Shift+F, ocho). Por
  // flanco, como las de estado: mantener F apretado medio segundo son treinta avances.
  // El campo es el cuanto porque es donde el juego lee el mando, o sea lo que hace falta
  // para colocar una pulsacion en el fotograma exacto al grabar una pelicula.
  if(taFields && menuPaused) {
    bool nowP = keyDown(GLFW_KEY_P);
    bool nowF = keyDown(GLFW_KEY_F);
    bool shift = keyDown(GLFW_KEY_LEFT_SHIFT)
              || keyDown(GLFW_KEY_RIGHT_SHIFT);
    if(nowP && !taPrev[0]) {
      bool p = !menuPaused->load(std::memory_order_relaxed);
      menuPaused->store(p, std::memory_order_relaxed);
      std::printf("[tas] %s\n", p ? "pausa" : "en marcha");
      std::fflush(stdout);
    }
    if(nowF && !taPrev[1]) {
      menuPaused->store(true, std::memory_order_relaxed);
      taFields->fetch_add(shift ? 8u : 1u, std::memory_order_relaxed);
    }
    taPrev[0] = nowP; taPrev[1] = nowF;
  }

  // --- rebobinado -------------------------------------------------------------
  // La tecla de retroceso rebobina MIENTRAS se mantenga apretada, que es como se usa: no
  // hay flanco aqui a proposito. La ventana sondea a la velocidad de la pantalla y el
  // nucleo gasta los pasos a la suya, asi que se pide con un tope de dos pendientes: sin
  // el, soltar la tecla dejaria una cola de peticiones que seguirian rebobinando solas.
  if(rwReq) {
    if(keyDown(GLFW_KEY_BACKSPACE)) {
      if(rwReq->load(std::memory_order_relaxed) < 2)
        rwReq->fetch_add(1, std::memory_order_relaxed);
    }
  }

  // --- los cuatro mandos ------------------------------------------------------
  // Cada conector lee UNA fuente, elegida en el dialogo de mando: el teclado, un mando
  // concreto de los que Windows tiene enchufados, o "automatico" (teclado + primer mando a
  // la vez), que es el comportamiento de siempre y sigue siendo el del jugador 1. Con
  // cuatro jugadores no puede ser siempre la mezcla: el teclado moveria a dos a la vez.
  {
    publishJoysticks();
    for(int p = 0; p < 4; p++) {
      Memory::PadPort& pp = mem->padPort[p];
      pp.connected = rt::padOn[p].load(std::memory_order_relaxed);
      u8 acc = (u8)rt::padAcc[p].load(std::memory_order_relaxed);
      if(acc != pp.accessory) {
        // Cambiar de accesorio a mitad de partida es enchufar otro pak: el Controller Pak
        // necesita su RAM formateada la primera vez que aparece.
        // La RAM del Controller Pak la formatea el joybus la primera vez que se usa.
        pp.accessory = acc;
      }
      if(!pp.connected) { pp.buttons = 0; pp.stickX = pp.stickY = 0; continue; }

      const PadMap& pm = loadPadMap(p);
      int dev = rt::padDev[p].load(std::memory_order_relaxed);   // -2 auto, -1 teclado, >=0 joystick
      u32 b = 0;
      float sx = 0.0f, sy = 0.0f;

      if(dev == -1 || dev == -2) {   // teclado (y en automatico, ademas del mando)
        auto down = [&](int key) { return key >= 0 && keyDown(key); };
        for(int i = 0; i < 14; i++) if(down(pm.key[i])) b |= kPadBits[i];
        // El teclado es todo-o-nada: pisar una tecla es llevar el stick al anillo. Sale al
        // eje maximo y la puerta octogonal de abajo convierte las diagonales en 69, que es
        // lo que da el mando de verdad cuando se apoya en una esquina del anillo.
        sx = (down(pm.key[14]) ? 85.0f : 0.0f) - (down(pm.key[15]) ? 85.0f : 0.0f);
        sy = (down(pm.key[16]) ? 85.0f : 0.0f) - (down(pm.key[17]) ? 85.0f : 0.0f);
      }

      // Que joystick fisico lee este conector. En automatico, el primero que haya (el
      // comportamiento de toda la vida); si el usuario ha elegido uno, ese y solo ese.
      int joy = dev >= 0 ? dev : (dev == -2 ? firstGamepad() : -1);
      GLFWgamepadstate gp;
      if(joy >= 0 && glfwJoystickIsGamepad(joy) && glfwGetGamepadState(joy, &gp)) {
        auto bt = [&](int i) { return i >= 0 && gp.buttons[i] == GLFW_PRESS; };
        // Un gatillo no es un boton: los codigos -2/-3 del mapa se resuelven contra los ejes.
        auto btm = [&](int i) {
          if(i == -2) return gp.axes[GLFW_GAMEPAD_AXIS_LEFT_TRIGGER]  > 0.0f;
          if(i == -3) return gp.axes[GLFW_GAMEPAD_AXIS_RIGHT_TRIGGER] > 0.0f;
          return bt(i);
        };
        for(int i = 0; i < 14; i++) if(btm(pm.gpb[i])) b |= kPadBits[i];
        // Alias de fabrica del mando: solo para los controles que el fichero NO redefine, o
        // remapear un boton dejaria puesto ademas el de antes.
        auto freeGp = [&](int i) { return !pm.setGp[i]; };
        if(freeGp(3) && bt(GLFW_GAMEPAD_BUTTON_BACK)) b |= 0x1000;   // START (alt)
        if(freeGp(9) && bt(GLFW_GAMEPAD_BUTTON_Y))    b |= 0x0010;   // R (alt)
        if(freeGp(2) && gp.axes[GLFW_GAMEPAD_AXIS_LEFT_TRIGGER]  > 0.0f) b |= 0x2000;  // Z
        if(freeGp(9) && gp.axes[GLFW_GAMEPAD_AXIS_RIGHT_TRIGGER] > 0.0f) b |= 0x0010;  // R
        // Stick derecho -> botones C (digital, con zona muerta). Los C no traen boton de
        // mando de fabrica, asi que esta es su unica via salvo que el usuario asigne uno.
        {
          float rx = gp.axes[GLFW_GAMEPAD_AXIS_RIGHT_X], ry = gp.axes[GLFW_GAMEPAD_AXIS_RIGHT_Y];
          if(freeGp(10) && ry < -0.5f) b |= 0x0008;  // C-arriba
          if(freeGp(11) && ry >  0.5f) b |= 0x0004;  // C-abajo
          if(freeGp(12) && rx < -0.5f) b |= 0x0002;  // C-izquierda
          if(freeGp(13) && rx >  0.5f) b |= 0x0001;  // C-derecha
        }
        // Stick izquierdo -> analogico. La zona muerta es RADIAL, no por ejes: una zona
        // muerta por ejes recorta un cuadrado y deja pasar la esquina, con lo que un stick
        // en reposo con deriva en las dos direcciones cuela un diagonal. Ademas se reescala
        // desde el borde de la zona muerta, o el valor daria un salto de 0 a 17 al cruzarla.
        float lx = gp.axes[GLFW_GAMEPAD_AXIS_LEFT_X], ly = -gp.axes[GLFW_GAMEPAD_AXIS_LEFT_Y];
        const float dz = 0.12f;                        // reposo del stick del anfitrion
        float len = std::sqrt(lx * lx + ly * ly);
        if(len > dz) {
          float g = ((len - dz) / (1.0f - dz)) / len;  // 0 en el borde de la zona muerta, 1 al fondo
          if(g > 1.0f / len) g = 1.0f / len;           // el recorrido del anfitrion puede pasar de 1
          sx = lx * g * 85.0f; sy = ly * g * 85.0f;    // +y de GLFW mira hacia abajo (ya invertido)
        }
      }

      // El anillo del mando es lo ULTIMO que toca la senal, igual que en la consola.
      padOctagon(sx, sy);
      pp.buttons = b;
      pp.stickX = (s8)(sx < 0.0f ? sx - 0.5f : sx + 0.5f);
      pp.stickY = (s8)(sy < 0.0f ? sy - 0.5f : sy + 0.5f);
      // El motor del Rumble Pak lo enciende el JUEGO por joybus; aqui solo se traslada al
      // mando fisico. Sin Rumble Pak en la ranura no hay nada que trasladar.
      setRumble(joy, pp.accessory == 2 && pp.rumble);
    }
  }

  static auto lastTick = std::chrono::steady_clock::now();
  auto now = std::chrono::steady_clock::now();
  if(now - lastTick < std::chrono::milliseconds(16)) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    return true;
  }
  lastTick = now;
#ifndef _WIN32
  ui::overlay::build();   // una vez por cuadro presentado; el dibujo va dentro del present
#endif

  auto expand5 = [](u32 val) -> u32 { return (val << 3) | (val >> 2); };

  // Snapshot VI state. Reads race the CPU writing RDRAM; that only tears the
  // picture, never crashes (bounds-checked), so no lock.
  u32 origin = mem->rcp.vi_origin & 0x1fff'ffff;
  u32 width  = mem->rcp.vi_width ? mem->rcp.vi_width : kSrcW;
  u32 type   = mem->rcp.vi_ctrl & 3;   // 0 blank, 2 = 16bpp, 3 = 32bpp
  // VI_WIDTH es el PASO de linea del framebuffer, no el ancho visible. Lo visible es la
  // ventana activa de VI_H_VIDEO escalada por X_SCALE, que es lo que barre el VI de la
  // consola. Casi siempre coinciden (H_VIDEO estandar = 640 relojes activos: X_SCALE 0x200
  // -> 320, 0x400 -> 640). En ENTRELAZADO no: Donkey Kong 64 arranca en 640x480 con serrate
  // y pone VI_WIDTH=1280 para que cada campo lea lineas alternas del mismo framebuffer. Con
  // el paso usado tambien como ancho la imagen salia cizallada (y capada a kMaxSrcW ademas,
  // con lo que el paso quedaba mal y cada fila se desplazaba): pantalla ilegible en toda la
  // intro del juego. Solo se recorta, nunca se agranda.
  u32 stride = width;
  { const u32 hv = mem->rcp.vi_hstart;
    const u32 hs = (hv >> 16) & 0x3ff, he = hv & 0x3ff;
    const u32 xsc = mem->rcp.vi_xscale & 0xfff;
    if(he > hs && xsc) { const u32 visW = ((he - hs) * xsc) >> 10;
                         if(visW && visW < width) width = visW; } }
  if(width > kMaxSrcW) width = kMaxSrcW;
  // La altura del framebuffer NO es 240 fija: la fija Y_SCALE (2.10, lineas de origen por
  // linea de pantalla) sobre las lineas activas del campo (NTSC 240, PAL 288, que se sacan
  // del total de V_SYNC). Es la misma derivacion que usa el volcado de framebuffer; tenerla
  // clavada a 240 dejaba la mitad de abajo en negro en las resoluciones altas y estiraba las
  // bajas.
  u32 ysc   = mem->rcp.vi_yscale & 0xfff;
  u32 baseH = (mem->rcp.viHalflines() >= 550) ? 288 : 240;
  u32 height = ysc ? ((baseH * ysc) >> 10) : baseH;
  if(height == 0 || height > kMaxSrcH) height = baseH;
  const u32 srcH = height;
  // Filas que el VI barre de verdad (ventana V_VIDEO): debajo la tele da borde negro, no la
  // RDRAM que sigue al framebuffer. Solo campo simple (serrate = entrelazado, sin tocar).
  const u32 visRows = (mem->rcp.vi_ctrl & 0x40) ? 0 : mem->rcp.viVisibleRows();

  frame.assign((usize)width * height, 0xff000000u);   // bytes 0,0,0,255 → black
  const auto& ram = mem->rdram;

  bool hiFrame = false;   // cuadro ya barrido por la GPU (escalado): sin filtros del VI
  // GPU-RDP con escalado interno: barrido desde su copia de alta resolucion. Sin los filtros
  // del VI (son de 1x; el detalle ya viene de la resolucion).
  if(gpurdp::upscale() > 1) {
    std::vector<u32> hi; u32 hw = 0, hh = 0;
    if(gpurdp::scanoutHi(ram.data(), (u32)ram.size(), origin, stride, width, height, type, hi, hw, hh,
                         kMaxSrcW, kMaxSrcH)) {
      width = hw; height = hh;
      frame.swap(hi);
      hiFrame = true;
    }
  }

  if(!hiFrame && std::getenv("KESTREL_VIDEO_TEST")) {
    for(u32 y = 0; y < height; y++) for(u32 x = 0; x < width; x++) {
      u32 R = x * 255 / width, G = y * 255 / height, B = 128;
      if((x % 32) == 0 || (y % 32) == 0) { R = G = B = 255; }
      frame[y * width + x] = 0xff000000u | (B << 16) | (G << 8) | R;   // R8G8B8A8
    }
    type = 99;
  }
  // Filtros del VI (AA de cobertura, divot, de-dither). El RDP deja en el framebuffer la
  // cobertura del pixel; el borde suave lo hace el VI al barrer. Con el cuadro de alta del
  // escalado no entra: los filtros son de 1x.
  const u32 viCtrl = mem->rcp.vi_ctrl;
  std::vector<u32> filt;
  if(!hiFrame && type != 99 && vi::active(viCtrl)) {
    filt.resize((usize)width * height);
    vi::fetchFiltered(ram.data(), ram.size(), mem->rdramHidden.data(), mem->rdramHidden.size(),
                      origin, stride, width, height, viCtrl, filt.data());
    for(u32 y = 0; y < height; y++) for(u32 x = 0; x < width; x++) {
      u32 c = filt[(usize)y * width + x];
      frame[y * width + x] = 0xff000000u | ((c & 0xff) << 16) | (c & 0xff00u) | ((c >> 16) & 0xff);
    }
  }

  if(hiFrame || !filt.empty()) {
    // ya hay pixeles (barrido de la GPU, o el camino filtrado del VI de arriba)
  } else if(type == 2) {  // RGBA5551, 2 bytes/pixel, big-endian
    for(u32 y = 0; y < height; y++) for(u32 x = 0; x < width; x++) {
      u32 p = origin + (y * stride + x) * 2;
      if(p + 1 >= ram.size()) continue;
      u32 px = ((u32)ram[p] << 8) | ram[p + 1];
      u32 R = expand5((px >> 11) & 0x1f), G = expand5((px >> 6) & 0x1f), B = expand5((px >> 1) & 0x1f);
      frame[y * width + x] = 0xff000000u | (B << 16) | (G << 8) | R;
    }
  } else if(type == 3) {  // RGBA8888, big-endian bytes R,G,B,A
    for(u32 y = 0; y < height; y++) for(u32 x = 0; x < width; x++) {
      u32 p = origin + (y * stride + x) * 4;
      if(p + 3 >= ram.size()) continue;
      frame[y * width + x] = 0xff000000u | ((u32)ram[p + 2] << 16) | ((u32)ram[p + 1] << 8) | ram[p];
    }
  }
  if(visRows && visRows < srcH && type != 99) {
    const u32 from = (u32)((u64)visRows * height / srcH);   // cuadro de alta: misma proporcion
    std::fill(frame.begin() + (usize)from * width, frame.end(), 0xff000000u);
  }

  // Pantalla partida en red: solo el trozo de este jugador (lo decide el anfitrion, campo a
  // campo). Antes del HUD, para que el HUD caiga dentro de lo que se ve.
  s_cropW = s_fullW = width; s_cropH = s_fullH = height;
  { u32 cx, cy, cw, ch;
    const bool split = netplay::viewCrop(width, height, cx, cy, cw, ch);
    // Al partir, el trozo propio se amplia a toda la ventana: GPU-RDP sube a 4x mientras dure
    // (KESTREL_SPLIT_UPSCALE, 0 = no tocar) y al volver a pantalla completa recupera el suyo.
    static bool s_split = false;
    static const u32 splitUp = [] {
      const char* e = std::getenv("KESTREL_SPLIT_UPSCALE");
      return e && e[0] ? (u32)std::atoi(e) : 4u;
    }();
    if(split != s_split && splitUp) {
      s_split = split;
      if(!split || gpurdp::upscale() < splitUp) gpurdp::requestUpscale(split ? splitUp : 0);
    }
    if(split) {
      std::vector<u32> sub((usize)cw * ch);
      for(u32 y = 0; y < ch; y++)
        std::memcpy(&sub[(usize)y * cw], &frame[(usize)(cy + y) * width + cx], (usize)cw * 4);
      frame.swap(sub);
      width = cw; height = ch; s_cropW = cw; s_cropH = ch;
    } }

  // Speed-gauge footer (CPU / RSP / RDRAM % of realtime). On unless disabled.
  if(rt::hud.load(std::memory_order_relaxed)) {
    double c = cpuPct   ? cpuPct->load(std::memory_order_relaxed)   : 0.0;
    double r = rspPct   ? rspPct->load(std::memory_order_relaxed)   : 0.0;
    double m = rdramPct ? rdramPct->load(std::memory_order_relaxed) : 0.0;
    drawHud(frame.data(), width, height, c, r, m);
  }

  if(const char* path = std::getenv("KESTREL_VIDEO_DUMP")) {
    dumpBmp(path, width, height, frame.data());   // every frame; last one = latest state
  }
  // KESTREL_NOPRESENT=1: ventana abierta y cuadro construido, pero sin tocar la cola de Vulkan.
  // Es la biseccion del coste de presentar: si con esto va rapido, el freno esta en el present
  // (candado de cola compartido con GPU-RDP), no en construir el cuadro ni en el barrido.
  static const bool noPresent = []{ const char* e = std::getenv("KESTREL_NOPRESENT"); return e && e[0] == '1'; }();
  auto tPres = std::chrono::steady_clock::now();
  if(v.gdi && !noPresent) presentGdi(v, frame.data(), width, height);
  else if(v.presentable && !noPresent) presentFrame(v, frame.data(), width, height);

  // Cuantos cuadros llegan DE VERDAD a la pantalla y cuanto cuesta cada present. El invitado
  // puede ir al 100% y verse a tirones igual si el bucle de ventana no sigue el ritmo, asi
  // que el ritmo de presentacion se mide aparte del de emulacion.
  static const bool hbPres = std::getenv("KESTREL_HEARTBEAT") != nullptr;
  if(hbPres) {
    static u64 nPres = 0, nsPres = 0;
    static auto t0 = std::chrono::steady_clock::now();
    nPres++;
    nsPres += (u64)std::chrono::duration_cast<std::chrono::nanoseconds>(
                  std::chrono::steady_clock::now() - tPres).count();
    auto el = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    if(el >= 5.0) {
      std::fprintf(stderr, "[hb] present: %.1f cuadros/s (%.2f ms de media en present) %ux%u\n",
                   nPres / el, nsPres / 1e6 / (double)nPres, width, height);
      nPres = 0; nsPres = 0; t0 = std::chrono::steady_clock::now();
    }
  }
  return true;
}

auto Presenter::close() -> void {
  if(vk) { destroyVulkan(*vk); delete vk; vk = nullptr; }
}

auto Presenter::start(Memory* m, std::atomic<bool>* sd,
                      const std::atomic<double>* cpu, const std::atomic<double>* rsp,
                      const std::atomic<double>* ram, const char* title) -> bool {
  mem = m; shutdown = sd; cpuPct = cpu; rspPct = rsp; rdramPct = ram;
  if(title && *title) windowTitle = std::string("kestrel64 - ") + title;
  return true;   // open()/pumpFrame() run later on the main thread
}

}  // namespace kestrel
