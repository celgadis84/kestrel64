// kestrel64 -- interfaz fuera de Windows: menu, biblioteca, ficha, opciones y mandos.
//
// Hace lo mismo que menu_win32.cpp / library_win32.cpp / gamecard_win32.cpp, pero dibujado con
// Dear ImGui dentro de la ventana del juego, porque GLFW no da menus ni dialogos nativos. El
// perfil, el catalogo de opciones y los datos de la ficha son los mismos ficheros comunes.
//
// Todo corre en el hilo principal salvo el recorrido de carpetas de la biblioteca y las
// llamadas de red que bloquean, que van cada una en su hilo y dejan el resultado con mutex.
#ifndef _WIN32

#include "overlay.hpp"
#include "menu.hpp"
#include "library.hpp"
#include "gamecard.hpp"
#include "optdefs.hpp"
#include "profile.hpp"
#include "../core/relaunch.hpp"
#include "../core/runtime.hpp"
#include "../core/system.hpp"
#include "../net/netplay.hpp"
#include "../video/capture.hpp"
#ifdef KESTREL_GPURDP
#include "../gpurdp/gpurdp.hpp"
#endif

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include "imgui.h"
#include "backends/imgui_impl_glfw.h"
#include "backends/imgui_impl_opengl3.h"
#include "backends/imgui_impl_opengl3_loader.h"
#include "backends/imgui_impl_vulkan.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <functional>
#include <mutex>
#include <spawn.h>
#include <string>
#include <thread>
#include <vector>

extern char** environ;

namespace fs = std::filesystem;

namespace kestrel::ui {

namespace {

// ---------------------------------------------------------------- nombres de teclas y botones

struct KeyName { const char* name; int code; };
const KeyName kKeys[] = {
  {"A", GLFW_KEY_A}, {"B", GLFW_KEY_B}, {"C", GLFW_KEY_C}, {"D", GLFW_KEY_D}, {"E", GLFW_KEY_E},
  {"F", GLFW_KEY_F}, {"G", GLFW_KEY_G}, {"H", GLFW_KEY_H}, {"I", GLFW_KEY_I}, {"J", GLFW_KEY_J},
  {"K", GLFW_KEY_K}, {"L", GLFW_KEY_L}, {"M", GLFW_KEY_M}, {"N", GLFW_KEY_N}, {"O", GLFW_KEY_O},
  {"P", GLFW_KEY_P}, {"Q", GLFW_KEY_Q}, {"R", GLFW_KEY_R}, {"S", GLFW_KEY_S}, {"T", GLFW_KEY_T},
  {"U", GLFW_KEY_U}, {"V", GLFW_KEY_V}, {"W", GLFW_KEY_W}, {"X", GLFW_KEY_X}, {"Y", GLFW_KEY_Y},
  {"Z", GLFW_KEY_Z}, {"0", GLFW_KEY_0}, {"1", GLFW_KEY_1}, {"2", GLFW_KEY_2}, {"3", GLFW_KEY_3},
  {"4", GLFW_KEY_4}, {"5", GLFW_KEY_5}, {"6", GLFW_KEY_6}, {"7", GLFW_KEY_7}, {"8", GLFW_KEY_8},
  {"9", GLFW_KEY_9}, {"KP_0", GLFW_KEY_KP_0}, {"KP_1", GLFW_KEY_KP_1}, {"KP_2", GLFW_KEY_KP_2},
  {"KP_3", GLFW_KEY_KP_3}, {"KP_4", GLFW_KEY_KP_4}, {"KP_5", GLFW_KEY_KP_5},
  {"KP_6", GLFW_KEY_KP_6}, {"KP_7", GLFW_KEY_KP_7}, {"KP_8", GLFW_KEY_KP_8},
  {"KP_9", GLFW_KEY_KP_9}, {"KP_ENTER", GLFW_KEY_KP_ENTER}, {"SPACE", GLFW_KEY_SPACE},
  {"APOSTROPHE", GLFW_KEY_APOSTROPHE}, {"COMMA", GLFW_KEY_COMMA}, {"MINUS", GLFW_KEY_MINUS},
  {"PERIOD", GLFW_KEY_PERIOD}, {"SLASH", GLFW_KEY_SLASH}, {"SEMICOLON", GLFW_KEY_SEMICOLON},
  {"EQUAL", GLFW_KEY_EQUAL}, {"LEFT_BRACKET", GLFW_KEY_LEFT_BRACKET},
  {"BACKSLASH", GLFW_KEY_BACKSLASH}, {"RIGHT_BRACKET", GLFW_KEY_RIGHT_BRACKET},
  {"GRAVE_ACCENT", GLFW_KEY_GRAVE_ACCENT}, {"ENTER", GLFW_KEY_ENTER}, {"TAB", GLFW_KEY_TAB},
  {"INSERT", GLFW_KEY_INSERT}, {"DELETE", GLFW_KEY_DELETE}, {"RIGHT", GLFW_KEY_RIGHT},
  {"LEFT", GLFW_KEY_LEFT}, {"DOWN", GLFW_KEY_DOWN}, {"UP", GLFW_KEY_UP},
  {"PAGE_UP", GLFW_KEY_PAGE_UP}, {"PAGE_DOWN", GLFW_KEY_PAGE_DOWN}, {"HOME", GLFW_KEY_HOME},
  {"END", GLFW_KEY_END}, {"LEFT_SHIFT", GLFW_KEY_LEFT_SHIFT},
  {"LEFT_CONTROL", GLFW_KEY_LEFT_CONTROL}, {"LEFT_ALT", GLFW_KEY_LEFT_ALT},
  {"RIGHT_SHIFT", GLFW_KEY_RIGHT_SHIFT}, {"RIGHT_CONTROL", GLFW_KEY_RIGHT_CONTROL},
  {"RIGHT_ALT", GLFW_KEY_RIGHT_ALT},
};
const KeyName kButtons[] = {
  {"A", GLFW_GAMEPAD_BUTTON_A}, {"B", GLFW_GAMEPAD_BUTTON_B}, {"X", GLFW_GAMEPAD_BUTTON_X},
  {"Y", GLFW_GAMEPAD_BUTTON_Y}, {"LEFT_BUMPER", GLFW_GAMEPAD_BUTTON_LEFT_BUMPER},
  {"RIGHT_BUMPER", GLFW_GAMEPAD_BUTTON_RIGHT_BUMPER}, {"BACK", GLFW_GAMEPAD_BUTTON_BACK},
  {"START", GLFW_GAMEPAD_BUTTON_START}, {"GUIDE", GLFW_GAMEPAD_BUTTON_GUIDE},
  {"LEFT_THUMB", GLFW_GAMEPAD_BUTTON_LEFT_THUMB}, {"RIGHT_THUMB", GLFW_GAMEPAD_BUTTON_RIGHT_THUMB},
  {"DPAD_UP", GLFW_GAMEPAD_BUTTON_DPAD_UP}, {"DPAD_RIGHT", GLFW_GAMEPAD_BUTTON_DPAD_RIGHT},
  {"DPAD_DOWN", GLFW_GAMEPAD_BUTTON_DPAD_DOWN}, {"DPAD_LEFT", GLFW_GAMEPAD_BUTTON_DPAD_LEFT},
};

// ---------------------------------------------------------------- estado

struct Item { std::string path, name, dir; };

struct Library {
  bool open = false, focus = false;
  std::string dir, filter, pick;     // pick = ruta elegida
  int sel = -1;
  std::vector<Item> items;           // copia del hilo principal
  std::string selPath; card::Header hdr; card::Meta meta; double selSince = 0; bool hdrOk = false;
  std::thread thr;
  std::mutex mx;
  std::vector<Item> found;           // lo que deja el hilo, bajo mx
  std::atomic<bool> stop{false}, scanning{false}, fresh{false};
};

struct Card {
  bool open = false, canPlay = false;
  std::string rom, key, msg;
  card::Header hdr;
  card::Meta meta;
  std::string field[5], notes;
  bool fav = false;
  std::vector<card::Cheat> cheats;
  std::vector<card::SaveFile> saves;
  std::vector<std::string> manuals;
  std::string newName, newCodes;
};

struct Browser {
  bool request = false, dirs = false;
  std::string title, dir, err;
  std::vector<std::string> exts;
  std::vector<std::pair<std::string, bool>> list;   // nombre, es carpeta
  std::function<void(const std::string&)> done;
};

struct Net {
  bool open = false;
  std::string port = "6464", relay, addr;
  std::thread thr;
  std::atomic<bool> busy{false};
  std::mutex mx;
  std::string msg;
};

struct Ui {
  Hooks hk;
  Profile prof;
  bool attached = false, relaunch = false;
  GLFWwindow* win = nullptr;
  float scale = 1.0f;
  // Dibujo
  bool ctx = false, gl = false, vk = false, frame = false;
  overlay::VkCtx vkc;
  VkFormat format = VK_FORMAT_UNDEFINED;
  VkRenderPass pass = VK_NULL_HANDLE;
  VkExtent2D extent{};
  std::vector<VkImage> images;
  std::vector<VkImageView> views;
  std::vector<VkFramebuffer> fbs;
  GLuint tex = 0;
  // Ventanas
  bool optOpen = false, padOpen = false, aboutOpen = false, askRelaunch = false;
  Profile draft;
  std::string optFilter;
  bool optAdv = false;
  int optCat = 0, padPort = 0;
  int capCtl = -1; bool capPad = false; bool capArmed = false;   // captura de tecla/boton
  double born = 0, lastMove = 0;
  ImVec2 lastMouse{-1, -1};
  bool wantKb = false, barOn = true;
  std::string toast; double toastUntil = 0;
};

Ui g;
Library lib;
Card cardDlg;
Browser br;
Net net;

auto say(const std::string& s) -> void {
  g.toast = s;
  g.toastUntil = glfwGetTime() + 4.0;
}

// ---------------------------------------------------------------- piezas de ImGui

auto inputCb(ImGuiInputTextCallbackData* d) -> int {
  if(d->EventFlag == ImGuiInputTextFlags_CallbackResize) {
    auto* s = (std::string*)d->UserData;
    s->resize((size_t)d->BufTextLen);
    d->Buf = s->data();
  }
  return 0;
}
auto inputStr(const char* label, std::string& s, ImGuiInputTextFlags f = 0) -> bool {
  return ImGui::InputText(label, s.data(), s.capacity() + 1, f | ImGuiInputTextFlags_CallbackResize, inputCb, &s);
}
auto inputMulti(const char* label, std::string& s, ImVec2 size) -> bool {
  return ImGui::InputTextMultiline(label, s.data(), s.capacity() + 1, size, ImGuiInputTextFlags_CallbackResize, inputCb, &s);
}
auto helpTip(const char* h) -> void {
  if(h && *h && ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) {
    ImGui::BeginTooltip();
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 32);
    ImGui::TextUnformatted(h);
    ImGui::PopTextWrapPos();
    ImGui::EndTooltip();
  }
}
// Ventana centrada que nunca sale mayor que la del emulador.
auto beginWin(const char* title, bool* open, float w, float h) -> bool {
  const ImVec2 d = ImGui::GetIO().DisplaySize;
  const float s = g.scale;
  ImGui::SetNextWindowSize(ImVec2(std::min(w * s, d.x - 16), std::min(h * s, d.y - 40)), ImGuiCond_Appearing);
  ImGui::SetNextWindowPos(ImVec2(d.x / 2, d.y / 2 + 10), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
  return ImGui::Begin(title, open, ImGuiWindowFlags_NoCollapse);
}

auto lower(std::string s) -> std::string {
  for(char& c : s) if(c >= 'A' && c <= 'Z') c += 32;
  return s;
}
auto contains(const std::string& hay, const std::string& needle) -> bool {
  return needle.empty() || lower(hay).find(lower(needle)) != std::string::npos;
}

auto openExternal(const std::string& path) -> void {
#ifdef __APPLE__
  const char* tool = "open";
#else
  const char* tool = "xdg-open";
#endif
  char* av[] = {const_cast<char*>(tool), const_cast<char*>(path.c_str()), nullptr};
  pid_t pid;
  if(posix_spawnp(&pid, tool, nullptr, nullptr, av, environ) != 0) say(std::string("No se pudo ejecutar ") + tool);
}

// ---------------------------------------------------------------- perfil -> emulador

auto profileWindowSize(const Profile& p, int& w, int& h) -> void {
  int s = std::atoi(p.get("winscale").c_str());
  if(s < 1 || s > 16) s = 2;
  w = 320 * s; h = 240 * s;
  int a = 0, b = 0;
  if(std::sscanf(p.get("winsize").c_str(), "%d%*[xX]%d", &a, &b) == 2 && a >= 64 && b >= 64) { w = a; h = b; }
}

auto ocNotStock(const Profile& p) -> bool {
  for(const char* id : {"oc_all", "oc_cpu", "oc_rsp", "oc_rdram"}) {
    const double x = std::atof(p.get(id).c_str());
    if(x > 0 && x != 1.0) return true;
  }
  return false;
}

// Trucos, rebobinado y texturas: el nucleo los recoge en reposo (rt::LiveOpts).
auto postCoreLive(const Profile& p) -> void {
  std::vector<std::pair<std::string, std::string>> env;
  std::vector<std::string> av;
  toEnv(p, env, av);
  auto get = [&](const char* n) {
    for(const auto& e : env) if(e.first == n) return e.second;
    return std::string();
  };
  rt::LiveOpts o;
  o.cheats = get("KESTREL_CHEATS");
  o.texfx = get("KESTREL_TEXFX"); o.texdump = get("KESTREL_TEXDUMP"); o.texpack = get("KESTREL_TEXPACK");
  const std::string rw = get("KESTREL_REWIND");
  o.rewind = !rw.empty() && rw != "0";
  const std::string mb = get("KESTREL_REWIND_MB"), iv = get("KESTREL_REWIND_FIELDS");
  if(!mb.empty()) o.rewindMb = (u32)std::strtoul(mb.c_str(), nullptr, 0);
  if(!iv.empty()) o.rewindFields = (u32)std::strtoul(iv.c_str(), nullptr, 0);
  static rt::LiveOpts last = rt::liveFromEnv();
  if(o == last) return;
  last = o;
  { std::lock_guard<std::mutex> lk(rt::liveMx); rt::liveCurrentLocked() = o; }
  rt::liveReq.store(true, std::memory_order_release);
}

auto applyLive(const Profile& p, bool windowToo) -> void {
  postCoreLive(p);
  rt::hud = p.getBool("hud");
  rt::audioOn = p.getBool("audio");
  rt::volume = std::clamp(std::atoi(p.get("volume").c_str()), 0, 100);
  const std::string t = p.get("throttle");
  rt::throttle = t == "1" ? 1 : t == "0" ? 0 : -1;
  int a = 0, b = 0;
  if(std::sscanf(p.get("aspect").c_str(), "%d%*[:xX]%d", &a, &b) != 2) a = b = 0;
  rt::aspectW = a; rt::aspectH = b;
  rt::videoFilter = std::max(0, rt::parseVideoFilter(p.get("filter").c_str()));
  if(windowToo) {
    int w, h;
    profileWindowSize(p, w, h);
    rt::winW = w; rt::winH = h;
    rt::winFull = p.getBool("fullscreen") ? 1 : 0;
    rt::winReq = 1;
  }
}

auto save() -> void {
  if(!saveProfile(g.prof)) say("No se pudo guardar el perfil en " + profilePath());
}

auto quit() -> void {
  if(g.hk.shutdown) g.hk.shutdown->store(true);
  if(g.win) glfwSetWindowShouldClose(g.win, GLFW_TRUE);
}

auto relaunchWithRom(const std::string& path) -> void {
  g.prof.set("rom", path);
  save();
  g.relaunch = true;
  quit();
}

auto setOpt(const Option& o, const std::string& val) -> void {
  g.prof.set(o.id, val);
  save();
  if(o.live) applyLive(g.prof, false);
  else g.askRelaunch = true;
}

auto fmtNum(double x, bool isInt) -> std::string {
  char b[64];
  if(isInt) { std::snprintf(b, sizeof b, "%lld", (long long)std::llround(x)); return b; }
  std::snprintf(b, sizeof b, "%.4f", x);
  std::string s = b;
  while(!s.empty() && s.back() == '0') s.pop_back();
  if(!s.empty() && s.back() == '.') s.pop_back();
  return s;
}
// Lo que el usuario escribe en un campo numerico; basura = se queda el valor anterior.
auto sanitize(const Option& o, const std::string& txt, const std::string& prev) -> std::string {
  if(txt.empty()) return txt;
  char* end = nullptr;
  double x = std::strtod(txt.c_str(), &end);
  while(end && *end == ' ') end++;
  if(end == txt.c_str() || (end && *end) || !std::isfinite(x)) return prev;
  if(o.max > o.min) x = std::clamp(x, o.min, o.max);
  return fmtNum(x, o.type == OType::Int);
}

// ---------------------------------------------------------------- explorador de ficheros

auto homeDir() -> std::string {
  const char* h = std::getenv("HOME");
  return h && *h ? h : "/";
}

auto browserList() -> void {
  br.list.clear(); br.err.clear();
  std::error_code ec;
  fs::directory_iterator it(br.dir, fs::directory_options::skip_permission_denied, ec), end;
  if(ec) { br.err = ec.message(); return; }
  for(; it != end; it.increment(ec)) {
    if(ec) break;
    const std::string n = it->path().filename().string();
    if(n.empty() || n[0] == '.') continue;
    std::error_code e2;
    if(it->is_directory(e2)) { br.list.push_back({n, true}); continue; }
    if(br.dirs) continue;
    const std::string x = lower(it->path().extension().string());
    if(br.exts.empty() || std::find(br.exts.begin(), br.exts.end(), x) != br.exts.end()) br.list.push_back({n, false});
  }
  std::sort(br.list.begin(), br.list.end(), [](const auto& a, const auto& b) {
    if(a.second != b.second) return a.second;
    return lower(a.first) < lower(b.first);
  });
}

auto browse(const char* title, std::string start, bool dirs, std::vector<std::string> exts,
            std::function<void(const std::string&)> done) -> void {
  std::error_code ec;
  if(!start.empty() && !fs::is_directory(start, ec)) start = fs::path(start).parent_path().string();
  if(start.empty() || !fs::is_directory(start, ec)) start = homeDir();
  br.title = title; br.dir = start; br.dirs = dirs; br.exts = std::move(exts); br.done = std::move(done);
  br.request = true;
  browserList();
}

const std::vector<std::string> kRomExt = {".z64", ".n64", ".v64", ".rom", ".zip", ".gz"};

auto drawBrowser() -> void {
  if(br.request) { ImGui::OpenPopup("###browser"); br.request = false; }
  const ImVec2 d = ImGui::GetIO().DisplaySize;
  ImGui::SetNextWindowSize(ImVec2(std::min(560 * g.scale, d.x - 16), std::min(400 * g.scale, d.y - 40)), ImGuiCond_Appearing);
  ImGui::SetNextWindowPos(ImVec2(d.x / 2, d.y / 2), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
  bool open = true;
  if(!ImGui::BeginPopupModal((br.title + "###browser").c_str(), &open)) return;
  std::string go, picked;
  if(ImGui::Button("Subir")) go = fs::path(br.dir).parent_path().string();
  ImGui::SameLine();
  if(ImGui::Button("Inicio")) go = homeDir();
  ImGui::SameLine();
  ImGui::SetNextItemWidth(-1);
  if(inputStr("##dir", br.dir, ImGuiInputTextFlags_EnterReturnsTrue)) go = br.dir;
  ImGui::BeginChild("##list", ImVec2(0, -ImGui::GetFrameHeightWithSpacing() - 4), ImGuiChildFlags_Borders);
  if(!br.err.empty()) ImGui::TextWrapped("%s", br.err.c_str());
  for(size_t i = 0; i < br.list.size(); i++) {
    ImGui::PushID((int)i);
    const auto& e = br.list[i];
    if(ImGui::Selectable((e.second ? "[" + e.first + "]" : e.first).c_str())) {
      const std::string full = (fs::path(br.dir) / e.first).string();
      if(e.second) go = full; else picked = full;
    }
    ImGui::PopID();
  }
  ImGui::EndChild();
  if(br.dirs) {
    if(ImGui::Button("Usar esta carpeta")) picked = br.dir;
    ImGui::SameLine();
  }
  if(ImGui::Button("Cancelar") || !open) ImGui::CloseCurrentPopup();
  if(!go.empty()) { br.dir = go; browserList(); }
  if(!picked.empty()) {
    ImGui::CloseCurrentPopup();
    auto f = std::move(br.done);
    if(f) f(picked);
  }
  ImGui::EndPopup();
}

// ---------------------------------------------------------------- ficha

const char* const kFields[5]      = {"year", "developer", "publisher", "genre", "players"};
const char* const kFieldLabels[5] = {"Anyo", "Desarrolla", "Edita", "Genero", "Jugadores"};

auto fmtTime(long long t) -> std::string {
  if(t <= 0) return "nunca";
  std::time_t tt = (std::time_t)t;
  std::tm tm{};
  localtime_r(&tt, &tm);
  char b[32];
  std::strftime(b, sizeof b, "%Y-%m-%d %H:%M", &tm);
  return b;
}
auto statsText(const card::Meta& m) -> std::string {
  const long long s = m.num("seconds");
  char b[160];
  std::snprintf(b, sizeof b, "Partidas: %lld   Tiempo: %lldh %02lldm   Ultima: %s", m.num("plays"),
                s / 3600, (s / 60) % 60, fmtTime(m.num("last")).c_str());
  return b;
}

auto openCard(const std::string& rom, bool canPlay) -> void {
  Card c;
  c.open = true; c.canPlay = canPlay; c.rom = rom;
  c.hdr = card::readHeader(rom);
  c.key = card::metaKey(rom, c.hdr);
  c.meta = card::metaLoad(c.key);
  for(int i = 0; i < 5; i++) c.field[i] = c.meta.str(kFields[i]);
  c.notes = c.meta.str("notes");
  c.fav = c.meta.flag("favorite");
  c.cheats = card::cheats(rom);
  c.saves = card::saves(rom);
  c.manuals = card::manuals(rom, c.hdr.name);
  cardDlg = std::move(c);
}

// Con el juego de la ficha en marcha, el .cht cambiado se relee al momento.
auto cheatsChanged() -> void {
  cardDlg.cheats = card::cheats(cardDlg.rom);
  if(!g.attached || cardDlg.rom != g.hk.rom) return;
  { std::lock_guard<std::mutex> lk(rt::liveMx); rt::liveCurrentLocked(); }
  rt::cheatsReq.store(true, std::memory_order_release);
  rt::liveReq.store(true, std::memory_order_release);
}

// true = pulsado "Jugar".
auto drawCard() -> bool {
  Card& c = cardDlg;
  if(!c.open) return false;
  bool play = false;
  if(beginWin((card::baseName(c.rom) + "###card").c_str(), &c.open, 600, 420)) {
    if(c.canPlay) {
      if(ImGui::Button("Jugar", ImVec2(110 * g.scale, 0))) { play = true; c.open = false; }
      ImGui::SameLine();
    }
    ImGui::TextUnformatted(c.hdr.ok ? c.hdr.name.c_str() : "(cabecera ilegible)");
    if(ImGui::BeginTabBar("##tabs")) {
      if(ImGui::BeginTabItem("Datos")) {
        ImGui::Text("Codigo %s   Region %c   CRC %s", c.hdr.cart.c_str(), c.hdr.region, c.hdr.crc.c_str());
        ImGui::TextUnformatted(statsText(c.meta).c_str());
        ImGui::Checkbox("Favorito", &c.fav);
        for(int i = 0; i < 5; i++) {
          ImGui::SetNextItemWidth(260 * g.scale);
          inputStr(kFieldLabels[i], c.field[i]);
        }
        ImGui::TextUnformatted("Notas");
        inputMulti("##notes", c.notes, ImVec2(-1, std::max(60.0f * g.scale, ImGui::GetContentRegionAvail().y - ImGui::GetFrameHeightWithSpacing() * 2)));
        if(ImGui::Button("Guardar")) {
          card::Meta m = card::metaLoad(c.key);   // otra sesion ha podido sumar tiempo
          for(int i = 0; i < 5; i++) m.setStr(kFields[i], c.field[i]);
          m.setStr("notes", c.notes);
          m.setFlag("favorite", c.fav);
          c.msg = card::metaSave(c.key, m) ? "Guardado." : "No se pudo guardar.";
          c.meta = m;
          lib.hdrOk = false;
        }
        ImGui::EndTabItem();
      }
      if(ImGui::BeginTabItem("Trucos")) {
        ImGui::BeginChild("##cheats", ImVec2(0, -ImGui::GetFrameHeightWithSpacing() * 5 - 8), ImGuiChildFlags_Borders);
        int del = -1, flip = -1;
        for(int i = 0; i < (int)c.cheats.size(); i++) {
          const card::Cheat& t = c.cheats[i];
          ImGui::PushID(i);
          bool on = t.on;
          if(ImGui::Checkbox(t.name.empty() ? "(sin nombre)" : t.name.c_str(), &on)) flip = i;
          if(t.bad || t.inert) {
            ImGui::SameLine();
            ImGui::TextDisabled("%d ilegibles, %d sin efecto", t.bad, t.inert);
          }
          ImGui::SameLine(ImGui::GetContentRegionAvail().x - 50 * g.scale);
          if(ImGui::SmallButton("Borrar")) del = i;
          ImGui::PopID();
        }
        if(c.cheats.empty()) ImGui::TextDisabled("Sin trucos.");
        ImGui::EndChild();
        std::string err;
        if(flip >= 0) { c.msg = card::setCheat(c.rom, flip, !c.cheats[flip].on, err) ? "" : err; cheatsChanged(); }
        if(del >= 0) { c.msg = card::delCheat(c.rom, del, err) ? "Truco borrado." : err; cheatsChanged(); }
        inputStr("Nombre", c.newName);
        inputMulti("Codigos", c.newCodes, ImVec2(0, ImGui::GetFrameHeightWithSpacing() * 2));
        if(ImGui::Button("Anadir") && !c.newCodes.empty()) {
          if(card::addCheat(c.rom, c.newName, c.newCodes, true, err)) { c.newName.clear(); c.newCodes.clear(); c.msg = "Truco anadido."; }
          else c.msg = err;
          cheatsChanged();
        }
        ImGui::EndTabItem();
      }
      if(ImGui::BeginTabItem("Partidas")) {
        for(const auto& s : c.saves)
          ImGui::BulletText("%s  %llu bytes  %s\n%s", s.label.c_str(), s.size, fmtTime(s.mtime).c_str(), s.file.c_str());
        if(c.saves.empty()) ImGui::TextDisabled("Sin partidas guardadas.");
        ImGui::EndTabItem();
      }
      if(ImGui::BeginTabItem("Manuales")) {
        for(size_t i = 0; i < c.manuals.size(); i++) {
          ImGui::PushID((int)i);
          if(ImGui::Selectable(card::baseName(c.manuals[i]).c_str())) openExternal(c.manuals[i]);
          ImGui::PopID();
        }
        if(c.manuals.empty()) ImGui::TextDisabled("Sin manuales.");
        ImGui::EndTabItem();
      }
      ImGui::EndTabBar();
    }
    if(!c.msg.empty()) ImGui::TextUnformatted(c.msg.c_str());
  }
  ImGui::End();
  return play;
}

// ---------------------------------------------------------------- biblioteca

auto scanStop() -> void {
  lib.stop = true;
  if(lib.thr.joinable()) lib.thr.join();
  lib.stop = false;
}

auto scanStart(const std::string& dir) -> void {
  scanStop();
  lib.dir = dir;
  lib.items.clear(); lib.sel = -1; lib.selPath.clear();
  lib.scanning = true;
  lib.thr = std::thread([dir] {
    std::vector<Item> out;
    std::error_code ec;
    fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end;
    while(!ec && it != end && !lib.stop) {
      const std::string n = it->path().filename().string();
      std::error_code e2;
      const bool link = it->is_symlink(e2);
      if(it->is_directory(e2)) {
        if(link || it.depth() >= 8 || (!n.empty() && n[0] == '.')) it.disable_recursion_pending();
      } else {
        const std::string x = lower(it->path().extension().string());
        if(!n.empty() && n[0] != '.' && std::find(kRomExt.begin(), kRomExt.end(), x) != kRomExt.end())
          out.push_back({it->path().string(), it->path().stem().string(), it->path().parent_path().filename().string()});
      }
      it.increment(ec);
    }
    std::sort(out.begin(), out.end(), [](const Item& a, const Item& b) { return lower(a.name) < lower(b.name); });
    std::lock_guard<std::mutex> lk(lib.mx);
    lib.found = std::move(out);
    lib.fresh = true;
    lib.scanning = false;
  });
}

auto libraryDir() -> std::string {
  std::error_code ec;
  std::string d = g.prof.get("romdir");
  if(!d.empty() && fs::is_directory(d, ec)) return d;
  d = fs::path(g.prof.get("rom")).parent_path().string();
  if(!d.empty() && fs::is_directory(d, ec)) return d;
  const fs::path ex = fs::path(exePath()).parent_path();
  for(const char* t : {"roms", "ROMs"})
    if(fs::is_directory(ex / t, ec)) return (ex / t).string();
  return homeDir();
}

auto openLibrary() -> void {
  lib.open = true; lib.focus = true; lib.pick.clear();
  const std::string d = libraryDir();
  if(d != lib.dir || lib.items.empty()) scanStart(d);
}

auto chooseRom(const std::string& path) -> void {
  g.prof.set("romdir", lib.dir);
  lib.pick = path;
}

// `standalone` = la biblioteca es la ventana entera (sin juego detras).
auto drawLibrary(bool standalone) -> void {
  if(!lib.open) return;
  if(lib.fresh) {
    std::lock_guard<std::mutex> lk(lib.mx);
    lib.items = std::move(lib.found);
    lib.fresh = false;
    const std::string last = g.prof.get("rom");
    lib.sel = lib.items.empty() ? -1 : 0;
    for(size_t i = 0; i < lib.items.size(); i++) if(lib.items[i].path == last) lib.sel = (int)i;
    lib.focus = true;
  }
  bool shown;
  if(standalone) {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    shown = ImGui::Begin("Biblioteca", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                         ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus);
  } else shown = beginWin("Biblioteca", &lib.open, 620, 440);
  if(shown) {
    if(ImGui::Button("Carpeta..."))
      browse("Carpeta de ROMs", lib.dir, true, {}, [](const std::string& d) {
        g.prof.set("romdir", d); save(); scanStart(d);
      });
    ImGui::SameLine();
    if(ImGui::Button("Abrir fichero..."))
      browse("Abrir ROM", lib.dir, false, kRomExt, [](const std::string& f) { chooseRom(f); });
    ImGui::SameLine();
    if(ImGui::Button("Actualizar")) scanStart(lib.dir);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-1);
    ImGui::InputTextWithHint("##filter", "Buscar", lib.filter.data(), lib.filter.capacity() + 1,
                             ImGuiInputTextFlags_CallbackResize, inputCb, &lib.filter);
    ImGui::TextDisabled("%s%s", lib.dir.c_str(), lib.scanning ? "   (buscando...)" : "");

    const bool playFirst = g.prof.get("select_action") == "play";
    std::string play, sheet;
    const float side = 230 * g.scale;
    ImGui::BeginChild("##roms", ImVec2(-side, 0), ImGuiChildFlags_Borders);
    for(int i = 0; i < (int)lib.items.size(); i++) {
      const Item& it = lib.items[i];
      if(!contains(it.name, lib.filter)) continue;
      ImGui::PushID(i);
      if(ImGui::Selectable(it.name.c_str(), i == lib.sel, ImGuiSelectableFlags_AllowDoubleClick)) {
        lib.sel = i;
        // Raton: un clic selecciona y dos abren. Teclado y mando: Entrar abre a la primera.
        if(ImGui::IsMouseDoubleClicked(0) || !ImGui::IsMouseReleased(0)) (playFirst ? play : sheet) = it.path;
      }
      if(ImGui::IsItemFocused()) lib.sel = i;
      if(i == lib.sel && lib.focus) { ImGui::SetKeyboardFocusHere(-1); ImGui::SetScrollHereY(); lib.focus = false; }
      ImGui::PopID();
    }
    if(lib.items.empty() && !lib.scanning) ImGui::TextWrapped("No hay ROMs en esta carpeta.");
    ImGui::EndChild();
    ImGui::SameLine();
    ImGui::BeginChild("##info", ImVec2(0, 0));
    if(lib.sel >= 0 && lib.sel < (int)lib.items.size()) {
      const Item& it = lib.items[lib.sel];
      if(it.path != lib.selPath) { lib.selPath = it.path; lib.selSince = glfwGetTime(); lib.hdrOk = false; }
      // La cabecera de un .zip cuesta descomprimirlo: solo cuando la seleccion se queda quieta.
      if(!lib.hdrOk && glfwGetTime() - lib.selSince > 0.25) {
        lib.hdr = card::readHeader(it.path);
        lib.meta = card::metaLoad(card::metaKey(it.path, lib.hdr));
        lib.hdrOk = true;
      }
      ImGui::TextWrapped("%s", it.name.c_str());
      ImGui::TextDisabled("%s", it.dir.c_str());
      ImGui::Separator();
      if(lib.hdrOk) {
        if(lib.hdr.ok) ImGui::Text("%s\nCodigo %s  Region %c", lib.hdr.name.c_str(), lib.hdr.cart.c_str(), lib.hdr.region);
        else ImGui::TextUnformatted("Cabecera ilegible");
        if(lib.meta.flag("favorite")) ImGui::TextUnformatted("Favorito");
        ImGui::TextWrapped("%s", statsText(lib.meta).c_str());
      }
      ImGui::Spacing();
      if(ImGui::Button("Jugar", ImVec2(-1, 0))) play = it.path;
      if(ImGui::Button("Ficha", ImVec2(-1, 0))) sheet = it.path;
    }
    ImGui::EndChild();
    if(!play.empty()) chooseRom(play);
    else if(!sheet.empty()) openCard(sheet, true);
  }
  ImGui::End();
}

// ---------------------------------------------------------------- opciones

auto drawOption(const Option& o, Profile& p) -> void {
  std::string val = p.get(o.id);
  ImGui::PushID(o.id);
  ImGui::SetNextItemWidth(220 * g.scale);
  switch(o.type) {
    case OType::Bool: {
      bool b = p.getBool(o.id);
      if(ImGui::Checkbox(o.label, &b)) p.set(o.id, b ? "1" : "0");
      break;
    }
    case OType::Choice: {
      const char* cur = val.c_str();
      for(int i = 0; i < o.nchoices; i++) if(val == o.choices[i].value) cur = o.choices[i].label;
      if(ImGui::BeginCombo(o.label, cur)) {
        for(int i = 0; i < o.nchoices; i++)
          if(ImGui::Selectable(o.choices[i].label, val == o.choices[i].value)) p.set(o.id, o.choices[i].value);
        ImGui::EndCombo();
      }
      break;
    }
    case OType::Int: case OType::Float: {
      const double step = o.step > 0 ? o.step : 1;
      const double n = o.max > o.min ? (o.max - o.min) / step : 0;
      if(n >= 1 && n <= 1000 && (o.type == OType::Int || o.step > 0) && !val.empty()) {
        int i = (int)std::llround((std::atof(val.c_str()) - o.min) / step);
        if(ImGui::SliderInt(o.label, &i, 0, (int)std::llround(n), val.c_str(), ImGuiSliderFlags_NoInput | ImGuiSliderFlags_AlwaysClamp))
          p.set(o.id, fmtNum(o.min + i * step, o.type == OType::Int));
        break;
      }
      static std::string prev;   // valor antes de empezar a escribir
      if(inputStr(o.label, val)) p.set(o.id, val);
      if(ImGui::IsItemActivated()) prev = p.get(o.id);
      if(ImGui::IsItemDeactivatedAfterEdit()) p.set(o.id, sanitize(o, val, prev));
      break;
    }
    default:
      if(inputStr(o.type == OType::Path ? "##path" : o.label, val)) p.set(o.id, val);
      if(o.type == OType::Path) {
        ImGui::SameLine();
        const std::string id = o.id;
        if(ImGui::Button("..."))
          browse(o.label, val, false, {}, [id](const std::string& f) { g.draft.set(id.c_str(), f); });
        ImGui::SameLine();
        if(ImGui::Button("Carpeta"))
          browse(o.label, val, true, {}, [id](const std::string& f) { g.draft.set(id.c_str(), f); });
        ImGui::SameLine();
        ImGui::TextUnformatted(o.label);
      }
      break;
  }
  helpTip(o.help);
  ImGui::PopID();
}

auto applyDraft() -> void {
  bool restart = false;
  const Category* c = categories();
  for(int i = 0; i < categoryCount(); i++)
    for(int k = 0; k < c[i].n; k++) {
      const Option& o = c[i].opts[k];
      if(!o.live && g.draft.get(o.id) != g.prof.get(o.id) && (o.env || !std::strcmp(o.id, "plugin"))) restart = true;
    }
  g.prof.v = g.draft.v;   // solo opciones: los mandos se guardan desde su ventana
  save();
  applyLive(g.prof, true);
  if(restart) g.askRelaunch = true;
}

auto drawOptions() -> void {
  if(!g.optOpen) return;
  if(beginWin("Opciones", &g.optOpen, 640, 440)) {
    const Category* cat = categories();
    ImGui::SetNextItemWidth(200 * g.scale);
    inputStr("Buscar", g.optFilter);
    ImGui::SameLine();
    ImGui::Checkbox("Mostrar avanzadas", &g.optAdv);
    const float foot = -ImGui::GetFrameHeightWithSpacing() - 4;
    ImGui::BeginChild("##cats", ImVec2(150 * g.scale, foot), ImGuiChildFlags_Borders);
    for(int i = 0; i < categoryCount(); i++)
      if(ImGui::Selectable(cat[i].label, g.optCat == i && g.optFilter.empty())) { g.optCat = i; g.optFilter.clear(); }
    ImGui::EndChild();
    ImGui::SameLine();
    ImGui::BeginChild("##opts", ImVec2(0, foot), ImGuiChildFlags_Borders);
    for(int i = 0; i < categoryCount(); i++) {
      if(g.optFilter.empty() && i != g.optCat) continue;
      if(g.optFilter.empty() && cat[i].desc && *cat[i].desc) ImGui::TextWrapped("%s", cat[i].desc);
      for(int k = 0; k < cat[i].n; k++) {
        const Option& o = cat[i].opts[k];
        if(!g.optFilter.empty() ? !contains(std::string(o.label) + " " + o.id, g.optFilter) : (o.adv && !g.optAdv)) continue;
        drawOption(o, g.draft);
      }
    }
    ImGui::EndChild();
    if(ImGui::Button("Aceptar")) { applyDraft(); g.optOpen = false; }
    ImGui::SameLine();
    if(ImGui::Button("Aplicar")) applyDraft();
    ImGui::SameLine();
    if(ImGui::Button("Cancelar")) g.optOpen = false;
    ImGui::SameLine();
    if(ImGui::Button("Valores de fabrica")) {
      const Profile def = defaultProfile();
      const std::string rom = g.draft.get("rom"), dir = g.draft.get("romdir");
      g.draft.v = def.v;
      g.draft.set("rom", rom); g.draft.set("romdir", dir);
    }
  }
  ImGui::End();
}

// ---------------------------------------------------------------- mandos

auto padApply() -> void {
  save();
  for(int q = 0; q < 4; q++) {
    const std::string file = writePadFile(g.prof, q);
    const std::string var = "KESTREL_PAD" + std::to_string(q + 1);
    if(!file.empty()) setenv(var.c_str(), file.c_str(), 1);   // lo lee este mismo hilo
    rt::padOn[q] = padOn(g.prof, q);
    rt::padAcc[q] = padAcc(g.prof, q);
    {
      std::lock_guard<std::mutex> lk(rt::tpakMx);
      const std::string rom = padGbRom(g.prof, q);
      if(rom != rt::tpakRom[q]) { rt::tpakRom[q] = rom; rt::tpakGen[q]++; }
    }
    const std::string dev = padDevice(g.prof, q);
    int d = -3;
    if(dev == "kb") d = -1;
    else if(dev == "auto") d = -2;
    else if(!dev.empty()) {
      std::lock_guard<std::mutex> lk(rt::joyMx);
      for(int i = 0; i < rt::kMaxJoy; i++) if(rt::joyName[i] == dev) { d = i; break; }
    }
    rt::padDev[q] = d;
  }
  rt::padGen.fetch_add(1, std::memory_order_release);
}

// Espera la tecla o el boton del control que se esta reasignando. Escape cancela y Suprimir lo
// deja sin asignar. Antes de escuchar hay que soltarlo todo: el clic o Entrar que abrio la captura
// no cuenta.
auto padCapture() -> void {
  if(g.capCtl < 0) return;
  const PadCtl& c = padControls()[g.capCtl];
  auto& slot = g.prof.pad[g.padPort][c.id];
  if(glfwGetKey(g.win, GLFW_KEY_ESCAPE) == GLFW_PRESS) { g.capCtl = -1; return; }
  std::string hit;
  if(glfwGetKey(g.win, GLFW_KEY_DELETE) == GLFW_PRESS) hit = "-";
  else if(!g.capPad) {
    for(const auto& k : kKeys) if(glfwGetKey(g.win, k.code) == GLFW_PRESS) { hit = k.name; break; }
  } else {
    for(int j = 0; j <= GLFW_JOYSTICK_LAST && hit.empty(); j++) {
      GLFWgamepadstate st;
      if(!glfwJoystickIsGamepad(j) || !glfwGetGamepadState(j, &st)) continue;
      for(const auto& b : kButtons) if(st.buttons[b.code] == GLFW_PRESS) { hit = b.name; break; }
      if(hit.empty() && st.axes[GLFW_GAMEPAD_AXIS_LEFT_TRIGGER] > 0.5f) hit = "LEFT_TRIGGER";
      if(hit.empty() && st.axes[GLFW_GAMEPAD_AXIS_RIGHT_TRIGGER] > 0.5f) hit = "RIGHT_TRIGGER";
    }
  }
  if(hit.empty()) { g.capArmed = true; return; }
  if(!g.capArmed) return;
  if(hit == "-") hit.clear();
  (g.capPad ? slot.second : slot.first) = hit;
  g.capCtl = -1;
  padApply();
}

auto drawPads() -> void {
  if(!g.padOpen) { g.capCtl = -1; return; }
  if(beginWin("Mandos", &g.padOpen, 520, 440)) {
    if(ImGui::BeginTabBar("##ports")) {
      for(int q = 0; q < 4; q++) {
        if(!ImGui::BeginTabItem(("Mando " + std::to_string(q + 1)).c_str())) continue;
        if(g.padPort != q) { g.padPort = q; g.capCtl = -1; }
        bool on = padOn(g.prof, q);
        if(ImGui::Checkbox("Conectado", &on)) {
          setPadOn(g.prof, q, on);
          if(on && padDevice(g.prof, q).empty()) setPadDevice(g.prof, q, "kb");
          padApply();
        }
        std::vector<std::pair<std::string, std::string>> devs = {{"auto", "Automatico"}, {"kb", "Teclado"}};
        {
          std::lock_guard<std::mutex> lk(rt::joyMx);
          for(const auto& n : rt::joyName) if(!n.empty()) devs.push_back({n, n});
        }
        const std::string dev = padDevice(g.prof, q);
        std::string cur = dev.empty() ? "Ninguno" : dev;
        for(const auto& d : devs) if(d.first == dev) cur = d.second;
        ImGui::SetNextItemWidth(240 * g.scale);
        if(ImGui::BeginCombo("Dispositivo", cur.c_str())) {
          for(size_t i = 0; i < devs.size(); i++) {
            ImGui::PushID((int)i);
            if(ImGui::Selectable(devs[i].second.c_str(), devs[i].first == dev)) { setPadDevice(g.prof, q, devs[i].first); padApply(); }
            ImGui::PopID();
          }
          ImGui::EndCombo();
        }
        static const char* kAcc[4] = {"Nada", "Controller Pak", "Rumble Pak", "Transfer Pak"};
        int acc = std::clamp(padAcc(g.prof, q), 0, 3);
        ImGui::SetNextItemWidth(240 * g.scale);
        if(ImGui::Combo("Accesorio", &acc, kAcc, 4)) { setPadAcc(g.prof, q, acc); padApply(); }
        if(acc == 3) {
          const std::string gb = padGbRom(g.prof, q);
          if(ImGui::Button("ROM de Game Boy..."))
            browse("ROM de Game Boy", gb, false, {".gb", ".gbc"}, [q](const std::string& f) { setPadGbRom(g.prof, q, f); padApply(); });
          ImGui::SameLine();
          ImGui::TextUnformatted(gb.empty() ? "(ninguna)" : card::baseName(gb).c_str());
        }
        if(ImGui::Button("Controles de fabrica")) { g.prof.pad[q] = defaultProfile().pad[q]; padApply(); }
        if(ImGui::BeginTable("##ctl", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_BordersInnerV)) {
          ImGui::TableSetupScrollFreeze(0, 1);
          ImGui::TableSetupColumn("Control"); ImGui::TableSetupColumn("Tecla"); ImGui::TableSetupColumn("Boton");
          ImGui::TableHeadersRow();
          for(int i = 0; i < padControlCount(); i++) {
            const PadCtl& c = padControls()[i];
            const auto it = g.prof.pad[q].find(c.id);
            for(int col = 0; col < 3; col++) {
              ImGui::TableNextColumn();
              if(!col) { ImGui::TextUnformatted(c.label); continue; }
              const std::string v = it == g.prof.pad[q].end() ? "" : col == 1 ? it->second.first : it->second.second;
              const bool cap = g.capCtl == i && g.capPad == (col == 2);
              ImGui::PushID(i * 4 + col);
              if(ImGui::Button(cap ? "Pulsa..." : v.empty() || v == "-" ? "(nada)" : v.c_str(), ImVec2(-1, 0))) {
                g.capCtl = i; g.capPad = col == 2; g.capArmed = false;
              }
              ImGui::PopID();
            }
          }
          ImGui::EndTable();
        }
        ImGui::EndTabItem();
      }
      ImGui::EndTabBar();
    }
  } else g.capCtl = -1;
  ImGui::End();
  padCapture();
}

// ---------------------------------------------------------------- red

auto netRun(std::function<bool(std::string&)> f, const char* okMsg) -> void {
  if(net.busy) return;
  if(net.thr.joinable()) net.thr.join();
  net.busy = true;
  net.thr = std::thread([f = std::move(f), okMsg] {
    std::string err;
    const bool ok = f(err);
    std::lock_guard<std::mutex> lk(net.mx);
    net.msg = ok ? okMsg : err.empty() ? "No se pudo conectar." : err;
    net.busy = false;
  });
}

auto drawNet() -> void {
  if(!net.open) return;
  if(beginWin("Partida en red", &net.open, 420, 300)) {
    const netplay::Status s = netplay::status();
    if(s.active) {
      ImGui::Text("%s   Jugador %d de %d", s.host ? "Anfitrion" : "Invitado", s.slot + 1, s.players);
      ImGui::Text("%s   Retardo %u campos   Espera %.1f ms", s.synced ? "Sincronizado" : "Sincronizando", s.delay, s.waitMs);
      if(!s.peer.empty()) ImGui::Text("Direccion: %s", s.peer.c_str());
      if(!s.publicAddr.empty()) ImGui::Text("Direccion publica: %s", s.publicAddr.c_str());
      if(!s.room.empty()) ImGui::Text("Sala: %s", s.room.c_str());
      if(s.desyncs) ImGui::Text("Desincronias: %u", s.desyncs);
      if(!s.msg.empty()) ImGui::TextWrapped("%s", s.msg.c_str());
      if(ImGui::Button("Salir de la partida")) netplay::stop();
    } else {
      ImGui::SeparatorText("Crear");
      ImGui::SetNextItemWidth(90 * g.scale);
      inputStr("Puerto", net.port, ImGuiInputTextFlags_CharsDecimal);
      inputStr("Rele (opcional)", net.relay);
      ImGui::BeginDisabled(net.busy);
      if(ImGui::Button("Crear partida")) {
        const int port = std::atoi(net.port.c_str());
        const std::string relay = net.relay;
        if(port < 1 || port > 65535) { std::lock_guard<std::mutex> lk(net.mx); net.msg = "Puerto no valido."; }
        else netRun([port, relay](std::string& e) { return netplay::host((u16)port, e, relay); }, "Partida creada.");
      }
      ImGui::SeparatorText("Unirse");
      inputStr("Direccion o sala", net.addr);
      if(ImGui::Button("Unirse") && !net.addr.empty()) {
        const std::string a = net.addr;
        netRun([a](std::string& e) { return netplay::join(a, e); }, "Conectado.");
      }
      ImGui::EndDisabled();
      if(net.busy) ImGui::TextUnformatted("Conectando...");
    }
    std::lock_guard<std::mutex> lk(net.mx);
    if(!net.msg.empty()) ImGui::TextWrapped("%s", net.msg.c_str());
  }
  ImGui::End();
}

// ---------------------------------------------------------------- acciones y barra de menu

auto togglePause() -> void { if(g.hk.paused) g.hk.paused->store(!g.hk.paused->load()); }
auto toggleView() -> void { std::string e; if(!netplay::toggleView(e)) say(e); }
auto screenshot() -> void { capture::requestScreenshot(); say("Captura guardada"); }
auto toggleVideo() -> void { const bool was = capture::recording(); capture::toggleVideo(); say(was ? "Video terminado" : "Grabando video"); }
auto toggleFull() -> void {
  g.prof.set("fullscreen", g.prof.getBool("fullscreen") ? "0" : "1");
  save();
  applyLive(g.prof, true);
}
auto openOptions() -> void { g.draft = g.prof; g.optOpen = true; }
auto browseRom() -> void {
  browse("Abrir ROM", g.prof.get("rom"), false, kRomExt, [](const std::string& f) { relaunchWithRom(f); });
}

auto optMenu(const char* id, const char* text) -> void {
  const Option* o = findOption(id);
  if(!o) return;
  if(o->type == OType::Bool) {
    const bool b = g.prof.getBool(id);
    if(ImGui::MenuItem(text, nullptr, b)) setOpt(*o, b ? "0" : "1");
  } else if(o->type == OType::Choice && ImGui::BeginMenu(text)) {
    const std::string cur = g.prof.get(id);
    for(int i = 0; i < o->nchoices; i++)
      if(ImGui::MenuItem(o->choices[i].label, nullptr, cur == o->choices[i].value) && cur != o->choices[i].value)
        setOpt(*o, o->choices[i].value);
    ImGui::EndMenu();
  }
}

auto speedItem(const char* text, const char* throttle) -> void {
  const bool hw = g.prof.get("speedmode") == "hw";
  const bool sel = throttle ? !hw && g.prof.get("throttle") == throttle : hw;
  if(!ImGui::MenuItem(text, nullptr, sel) || sel) return;
  g.prof.set("speedmode", throttle ? "libre" : "hw");
  g.prof.set("throttle", throttle ? throttle : "auto");
  save();
  applyLive(g.prof, false);
  // El modo fiel anula el overclock, y eso solo se decide al arrancar.
  if((!throttle || hw) && ocNotStock(g.prof)) g.askRelaunch = true;
}

auto drawBar() -> void {
  if(!ImGui::BeginMainMenuBar()) return;
  if(ImGui::BeginMenu("Archivo")) {
    if(ImGui::MenuItem("Biblioteca...", "Ctrl+O")) openLibrary();
    if(ImGui::MenuItem("Abrir fichero...")) browseRom();
    if(ImGui::MenuItem("Ficha del juego...", nullptr, false, !g.hk.rom.empty())) openCard(g.hk.rom, false);
    const bool pf = g.prof.get("select_action") == "play";
    if(ImGui::MenuItem("Jugar sin pasar por la ficha", nullptr, pf)) { g.prof.set("select_action", pf ? "card" : "play"); save(); }
    ImGui::Separator();
    if(ImGui::MenuItem("Reiniciar el emulador")) g.askRelaunch = true;
    if(ImGui::MenuItem("Salir")) quit();
    ImGui::EndMenu();
  }
  if(ImGui::BeginMenu("Emulacion")) {
    if(ImGui::MenuItem("Pausa", "Ctrl+P", g.hk.paused && g.hk.paused->load())) togglePause();
    if(ImGui::MenuItem("RESET de la consola", "Ctrl+R")) rt::resetReq = true;
    ImGui::Separator();
    const int slot = g.hk.stSlot ? g.hk.stSlot->load() : 0;
    if(ImGui::MenuItem("Guardar estado", "F5") && g.hk.stSave) g.hk.stSave->store(slot);
    if(ImGui::MenuItem("Cargar estado", "F7") && g.hk.stLoad) g.hk.stLoad->store(slot);
    if(ImGui::BeginMenu("Ranura")) {
      for(int i = 0; i < 10; i++)
        if(ImGui::MenuItem(("Ranura " + std::to_string(i)).c_str(), nullptr, i == slot) && g.hk.stSlot) g.hk.stSlot->store(i);
      ImGui::EndMenu();
    }
    ImGui::Separator();
    if(ImGui::BeginMenu("Velocidad")) {
      speedItem("Fiel a la consola", nullptr);
      speedItem("Automatica", "auto");
      speedItem("Limitada a tiempo real", "1");
      speedItem("Sin limite", "0");
      ImGui::EndMenu();
    }
    optMenu("rewind", "Rebobinado (tecla Retroceso)");
    ImGui::EndMenu();
  }
  if(ImGui::BeginMenu("Video")) {
    if(ImGui::BeginMenu("Tamano de ventana")) {
      const bool free = !g.prof.get("winsize").empty() || g.prof.getBool("fullscreen");
      const int cur = std::atoi(g.prof.get("winscale").c_str());
      for(int n = 1; n <= 7; n++) {
        char t[32];
        std::snprintf(t, sizeof t, "%dx  (%d x %d)", n, 320 * n, 240 * n);
        if(ImGui::MenuItem(t, nullptr, !free && cur == n)) {
          g.prof.set("winscale", std::to_string(n));
          g.prof.set("winsize", "");
          g.prof.set("fullscreen", "0");
          save();
          applyLive(g.prof, true);
        }
      }
      ImGui::EndMenu();
    }
    optMenu("aspect", "Aspecto");
    optMenu("filter", "Filtro de imagen");
    if(ImGui::MenuItem("Pantalla completa", "F11", g.prof.getBool("fullscreen"))) toggleFull();
    if(ImGui::MenuItem("Captura de pantalla", "F9")) screenshot();
    if(ImGui::MenuItem("Grabar video", "F8", capture::recording())) toggleVideo();
    ImGui::Separator();
    optMenu("plugin", "Rasterizador");
    optMenu("upscale", "Escalado interno");
    optMenu("texfx", "Realce de texturas");
    optMenu("noaa", "Antialiasing del RDP");
    optMenu("hud", "HUD de telemetria");
    ImGui::EndMenu();
  }
  if(ImGui::BeginMenu("Audio")) {
    optMenu("audio", "Sonido");
    if(ImGui::BeginMenu("Volumen")) {
      const int cur = rt::volume;
      for(int n = 0; n <= 100; n += 25)
        if(ImGui::MenuItem((std::to_string(n) + " %").c_str(), nullptr, cur == n)) {
          g.prof.set("volume", std::to_string(n));
          save();
          applyLive(g.prof, false);
        }
      ImGui::EndMenu();
    }
    ImGui::EndMenu();
  }
  if(ImGui::BeginMenu("Consola")) {
    optMenu("tvtype", "Norma de television");
    optMenu("rdram", "Memoria (Expansion Pak)");
    optMenu("savetype", "Tipo de guardado");
    optMenu("rtc", "Reloj de cartucho");
    optMenu("mouse", "Raton N64");
    ImGui::EndMenu();
  }
  if(ImGui::BeginMenu("Red")) {
    const netplay::Status s = netplay::status();
    if(ImGui::MenuItem("Partida en red...")) net.open = true;
    if(ImGui::MenuItem("Pantalla partida", "F4", false, s.active && s.host)) toggleView();
    if(ImGui::MenuItem("Salir de la partida", nullptr, false, s.active)) netplay::stop();
    ImGui::EndMenu();
  }
  if(ImGui::BeginMenu("Opciones")) {
    if(ImGui::MenuItem("Mandos...")) g.padOpen = true;
    if(ImGui::MenuItem("Todas...", "F12")) openOptions();
    ImGui::EndMenu();
  }
  if(ImGui::BeginMenu("Ayuda")) {
    if(ImGui::MenuItem("Acerca de...")) g.aboutOpen = true;
    ImGui::EndMenu();
  }
  ImGui::EndMainMenuBar();
}

auto drawAbout() -> void {
  if(!g.aboutOpen) return;
  if(beginWin("Acerca de", &g.aboutOpen, 440, 220)) {
    ImGui::Text("kestrel64 %s", System::kVersion);
    ImGui::TextWrapped("Teclado de fabrica: X=A, C=B, Espacio=Z, Enter=Start, Q/E=L/R, flechas=cruceta, "
                       "I/J/K/L=botones C, W/A/S/D=stick.\n\nF5 guarda, F7 carga, F6 cambia de ranura. "
                       "El menu aparece al mover el raton.");
    ImGui::TextWrapped("Perfil: %s", profilePath().c_str());
  }
  ImGui::End();
}

auto drawRelaunch() -> void {
  if(g.askRelaunch) { ImGui::OpenPopup("Reiniciar"); g.askRelaunch = false; }
  const ImVec2 d = ImGui::GetIO().DisplaySize;
  ImGui::SetNextWindowPos(ImVec2(d.x / 2, d.y / 2), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
  if(!ImGui::BeginPopupModal("Reiniciar", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) return;
  ImGui::PushTextWrapPos(380 * g.scale);
  ImGui::TextUnformatted("Las opciones de arranque solo se aplican al reiniciar. Reiniciar el emulador ahora?\n"
                         "(La partida en curso se pierde; guarda estado con F5 antes si quieres.)");
  ImGui::PopTextWrapPos();
  if(ImGui::Button("Reiniciar", ImVec2(120 * g.scale, 0))) { g.relaunch = true; ImGui::CloseCurrentPopup(); quit(); }
  ImGui::SameLine();
  if(ImGui::Button("Ahora no", ImVec2(120 * g.scale, 0)) || ImGui::IsKeyPressed(ImGuiKey_Escape)) ImGui::CloseCurrentPopup();
  ImGui::EndPopup();
}

auto drawToast() -> void {
  if(g.toast.empty() || glfwGetTime() > g.toastUntil) return;
  const ImVec2 d = ImGui::GetIO().DisplaySize;
  ImGui::SetNextWindowPos(ImVec2(d.x / 2, d.y - 12), ImGuiCond_Always, ImVec2(0.5f, 1));
  ImGui::Begin("##toast", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
               ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings);
  ImGui::TextUnformatted(g.toast.c_str());
  ImGui::End();
}

auto anyWindow() -> bool {
  return lib.open || cardDlg.open || g.optOpen || g.padOpen || g.aboutOpen || net.open;
}

auto shortcuts() -> void {
  if(g.wantKb) return;
  const bool ctrl = ImGui::GetIO().KeyCtrl;
  auto hit = [](ImGuiKey k) { return ImGui::IsKeyPressed(k, false); };
  if(ctrl && hit(ImGuiKey_O)) openLibrary();
  if(ctrl && hit(ImGuiKey_P)) togglePause();
  if(ctrl && hit(ImGuiKey_R)) rt::resetReq = true;
  if(hit(ImGuiKey_F4) && netplay::status().host) toggleView();
  if(hit(ImGuiKey_F8)) toggleVideo();
  if(hit(ImGuiKey_F9)) screenshot();
  if(hit(ImGuiKey_F11)) toggleFull();
  if(hit(ImGuiKey_F12)) openOptions();
}

auto dropCb(GLFWwindow*, int n, const char** paths) -> void {
  if(n < 1) return;
  const std::string p = paths[0], x = lower(fs::path(p).extension().string());
  if(std::find(kRomExt.begin(), kRomExt.end(), x) == kRomExt.end()) { say("No es una ROM de N64: " + card::baseName(p)); return; }
  if(g.attached) relaunchWithRom(p);
  else chooseRom(p);
}

// ---------------------------------------------------------------- contexto de ImGui

auto initCtx(GLFWwindow* win) -> void {
  g.win = win;
  IMGUI_CHECKVERSION();
  ImGui::CreateContext();
  ImGuiIO& io = ImGui::GetIO();
  io.IniFilename = nullptr;   // nada de imgui.ini en la carpeta desde la que se lance
  io.LogFilename = nullptr;
  ImGui::StyleColorsDark();
  float sx = 1, sy = 1;
#ifndef __APPLE__
  glfwGetWindowContentScale(win, &sx, &sy);   // en macOS las coordenadas ya son logicas
#endif
  g.scale = std::clamp(sx, 1.0f, 4.0f);
  ImFontConfig fc;
  fc.SizePixels = std::floor(13.0f * g.scale);
  io.Fonts->AddFontDefault(&fc);
  ImGui::GetStyle().ScaleAllSizes(g.scale);
  glfwSetDropCallback(win, dropCb);
  g.ctx = true;
  g.born = g.lastMove = glfwGetTime();
}

#ifdef KESTREL_GPURDP
struct QueueGuard {
  bool on;
  explicit QueueGuard(bool s) : on(s) { if(on) gpurdp::queueLock(); }
  ~QueueGuard() { if(on) gpurdp::queueUnlock(); }
};
#else
struct QueueGuard { explicit QueueGuard(bool) {} };
#endif

auto vkBackendStop() -> void {
  if(!g.vk) return;
  ImGui_ImplVulkan_Shutdown();
  g.vk = false;
  if(g.pass) vkDestroyRenderPass(g.vkc.dev, g.pass, nullptr);
  g.pass = VK_NULL_HANDLE;
}

auto vkBackendStart(VkFormat format, u32 images) -> bool {
  VkAttachmentDescription at{};
  at.format = format;
  at.samples = VK_SAMPLE_COUNT_1_BIT;
  at.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;   // la imagen del juego ya esta puesta
  at.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  at.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
  at.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
  at.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
  at.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
  VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
  VkSubpassDescription sub{};
  sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
  sub.colorAttachmentCount = 1;
  sub.pColorAttachments = &ref;
  VkRenderPassCreateInfo ci{};
  ci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
  ci.attachmentCount = 1; ci.pAttachments = &at;
  ci.subpassCount = 1; ci.pSubpasses = &sub;
  if(vkCreateRenderPass(g.vkc.dev, &ci, nullptr, &g.pass) != VK_SUCCESS) { g.pass = VK_NULL_HANDLE; return false; }
  ImGui_ImplVulkan_InitInfo in{};
  in.ApiVersion = VK_API_VERSION_1_0;
  in.Instance = g.vkc.instance;
  in.PhysicalDevice = g.vkc.phys;
  in.Device = g.vkc.dev;
  in.QueueFamily = g.vkc.qfamily;
  in.Queue = g.vkc.queue;
  in.DescriptorPoolSize = 8;
  in.RenderPass = g.pass;
  in.MinImageCount = 2;
  in.ImageCount = std::max<u32>(2, images);
  in.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
  if(!ImGui_ImplVulkan_Init(&in)) return false;
  g.vk = true;
  g.format = format;
  // Sube la fuente por la cola ahora, con el candado: hacerlo en el primer cuadro competiria con
  // los envios de GPU-RDP.
  QueueGuard qg(g.vkc.shared);
  return ImGui_ImplVulkan_CreateFontsTexture();
}

}  // namespace

// ==================================================================== superposicion

namespace overlay {

auto createGlWindow(int w, int h, const char* title, GLFWmonitor* mon) -> GLFWwindow* {
  glfwDefaultWindowHints();
  glfwWindowHint(GLFW_CLIENT_API, GLFW_OPENGL_API);
#ifdef __APPLE__
  glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
  glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 2);
  glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
  glfwWindowHint(GLFW_OPENGL_FORWARD_COMPAT, GLFW_TRUE);
#else
  glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
  glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 0);
#endif
  GLFWwindow* win = glfwCreateWindow(w, h, title, mon, nullptr);
  if(!win) return nullptr;
  glfwMakeContextCurrent(win);
  glfwSwapInterval(0);   // el ritmo lo lleva el presentador; esperar aqui congela la ventana oculta
  return win;
}

auto initGl(GLFWwindow* win) -> bool {
  if(g.ctx || !win) return false;
  initCtx(win);
  ImGui_ImplGlfw_InitForOpenGL(win, true);
  if(!ImGui_ImplOpenGL3_Init(nullptr)) {
    std::fprintf(stderr, "[ui] OpenGL no arranca: ventana sin imagen\n");
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();
    g.ctx = false;
    return false;
  }
  g.gl = true;
  return true;
}

auto initVk(GLFWwindow* win, const VkCtx& ctx) -> bool {
  if(g.ctx || !win) return false;
  initCtx(win);
  g.vkc = ctx;
  ImGui_ImplGlfw_InitForVulkan(win, true);
  return true;
}

auto releaseSwapchain() -> void {
  for(auto f : g.fbs) vkDestroyFramebuffer(g.vkc.dev, f, nullptr);
  for(auto v : g.views) vkDestroyImageView(g.vkc.dev, v, nullptr);
  g.fbs.clear(); g.views.clear(); g.images.clear();
}

auto attachSwapchain(VkFormat format, const std::vector<VkImage>& images, VkExtent2D extent) -> void {
  if(!g.ctx || g.gl || images.empty()) return;
  releaseSwapchain();
  if(g.vk && g.format != format) vkBackendStop();
  if(!g.vk && !vkBackendStart(format, (u32)images.size())) {
    std::fprintf(stderr, "[ui] menu no disponible: Vulkan no crea su pase de dibujo\n");
    vkBackendStop();
    return;
  }
  g.extent = extent;
  for(VkImage img : images) {
    VkImageViewCreateInfo vi{};
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = img;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageView view = VK_NULL_HANDLE;
    if(vkCreateImageView(g.vkc.dev, &vi, nullptr, &view) != VK_SUCCESS) { releaseSwapchain(); return; }
    g.views.push_back(view);
    VkFramebufferCreateInfo fi{};
    fi.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fi.renderPass = g.pass;
    fi.attachmentCount = 1; fi.pAttachments = &view;
    fi.width = extent.width; fi.height = extent.height; fi.layers = 1;
    VkFramebuffer fb = VK_NULL_HANDLE;
    if(vkCreateFramebuffer(g.vkc.dev, &fi, nullptr, &fb) != VK_SUCCESS) { releaseSwapchain(); return; }
    g.fbs.push_back(fb);
  }
  g.images = images;
}

auto build() -> void {
  if(!g.ctx || (!g.gl && !g.vk)) return;
  ImGuiIO& io = ImGui::GetIO();
  // Flechas y mando mueven los dialogos; sin dialogos son del juego.
  const int nav = ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
  if(anyWindow() && g.capCtl < 0) io.ConfigFlags |= nav; else io.ConfigFlags &= ~nav;
  if(g.gl) ImGui_ImplOpenGL3_NewFrame(); else ImGui_ImplVulkan_NewFrame();
  ImGui_ImplGlfw_NewFrame();
  ImGui::NewFrame();
  shortcuts();

  const double now = glfwGetTime();
  if(io.MousePos.x != g.lastMouse.x || io.MousePos.y != g.lastMouse.y) { g.lastMouse = io.MousePos; g.lastMove = now; }
  const bool popup = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
  const bool onBar = ImGui::IsMousePosValid() && io.MousePos.y >= 0 && io.MousePos.y < 24 * g.scale && glfwGetWindowAttrib(g.win, GLFW_HOVERED);
  g.barOn = popup || anyWindow() || onBar || now - g.lastMove < 2.5 || now - g.born < 4.0;
  if(g.barOn) drawBar();

  drawLibrary(false);
  if(!lib.pick.empty()) { const std::string p = lib.pick; lib.pick.clear(); relaunchWithRom(p); }
  if(drawCard()) relaunchWithRom(cardDlg.rom);
  drawOptions();
  drawPads();
  drawNet();
  drawAbout();
  drawRelaunch();
  drawBrowser();
  drawToast();

  g.wantKb = io.WantTextInput || g.capCtl >= 0 || anyWindow() ||
             ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
  ImGui::Render();
  g.frame = true;
}

auto recordVk(VkCommandBuffer cmd, u32 idx) -> bool {
  if(!g.vk || !g.frame || idx >= g.fbs.size()) return false;
  ImDrawData* dd = ImGui::GetDrawData();
  if(!dd || dd->TotalVtxCount == 0) return false;
  VkImageMemoryBarrier b{};
  b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  b.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
  b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  b.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
  b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = g.images[idx];
  b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                       0, 0, nullptr, 0, nullptr, 1, &b);
  VkRenderPassBeginInfo bi{};
  bi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
  bi.renderPass = g.pass;
  bi.framebuffer = g.fbs[idx];
  bi.renderArea.extent = g.extent;
  vkCmdBeginRenderPass(cmd, &bi, VK_SUBPASS_CONTENTS_INLINE);
  ImGui_ImplVulkan_RenderDrawData(dd, cmd);
  vkCmdEndRenderPass(cmd);
  return true;
}

auto presentGl(const void* px, u32 w, u32 h, int x, int y, int dw, int dh, bool linear) -> void {
  if(!g.gl || !g.frame) return;
  int fw = 0, fh = 0;
  glfwGetFramebufferSize(g.win, &fw, &fh);
  glViewport(0, 0, fw, fh);
  glClearColor(0, 0, 0, 1);
  glClear(GL_COLOR_BUFFER_BIT);
  if(px && w && h) {
    if(!g.tex) glGenTextures(1, &g.tex);
    glBindTexture(GL_TEXTURE_2D, g.tex);
    const GLint f = linear ? GL_LINEAR : 0x2600 /* GL_NEAREST */;
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, f);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, f);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    // Formato interno sin alfa: el del N64 es cobertura, no opacidad.
    glTexImage2D(GL_TEXTURE_2D, 0, 0x1907 /* GL_RGB */, (GLsizei)w, (GLsizei)h, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
    // El backend de ImGui ya sabe dibujar un rectangulo con textura: se le da una lista propia
    // en pixeles, debajo de la del menu.
    ImDrawList dl(ImGui::GetDrawListSharedData());
    dl._ResetForNewFrame();
    dl.PushClipRect(ImVec2(0, 0), ImVec2((float)fw, (float)fh));
    dl.AddImage((ImTextureID)(intptr_t)g.tex, ImVec2((float)x, (float)y), ImVec2((float)(x + dw), (float)(y + dh)));
    dl.PopClipRect();
    ImDrawData dd;
    dd.Valid = true;
    dd.DisplaySize = ImVec2((float)fw, (float)fh);
    dd.FramebufferScale = ImVec2(1, 1);
    dd.AddDrawList(&dl);
    ImGui_ImplOpenGL3_RenderDrawData(&dd);
  }
  ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
  glfwSwapBuffers(g.win);
}

auto wantsKeyboard() -> bool { return g.wantKb; }

auto shutdown() -> void {
  scanStop();
  if(net.thr.joinable()) { netplay::stop(); net.thr.join(); }
  if(!g.ctx) return;
  releaseSwapchain();
  vkBackendStop();
  if(g.gl) {
    if(g.tex) glDeleteTextures(1, &g.tex);
    g.tex = 0;
    ImGui_ImplOpenGL3_Shutdown();
    g.gl = false;
  }
  ImGui_ImplGlfw_Shutdown();
  ImGui::DestroyContext();
  g.ctx = g.frame = g.wantKb = false;
  g.win = nullptr;
}

}  // namespace overlay

// ==================================================================== API comun del menu

auto attach(void* win, const Hooks& h) -> void {
  g.hk = h;
  g.win = (GLFWwindow*)win;
  g.prof = loadProfile();
  g.attached = true;
  if(g.prof.get("rom").empty()) g.prof.set("rom", h.rom);
  // El menu ensena lo que esta en marcha, no lo que dice el perfil: el emulador puede venir
  // lanzado por linea de ordenes con su propio entorno.
  g.prof.set("hud", rt::hud ? "1" : "0");
  g.prof.set("audio", rt::audioOn ? "1" : "0");
  g.prof.set("volume", std::to_string(rt::volume.load()));
  const int t = rt::throttle;
  g.prof.set("throttle", t < 0 ? "auto" : t ? "1" : "0");
  auto env = [](const char* n) -> const char* { const char* e = std::getenv(n); return e && *e ? e : nullptr; };
  if(const char* e = env("KESTREL_WINSCALE")) g.prof.set("winscale", e);
  if(const char* e = env("KESTREL_WINSIZE")) g.prof.set("winsize", e);
  if(const char* e = env("KESTREL_FULLSCREEN")) g.prof.set("fullscreen", e[0] == '0' ? "0" : "1");
  for(const char* id : {"rewind", "aspect", "filter", "plugin", "upscale", "texfx", "noaa", "tvtype",
                        "rdram", "savetype", "rtc", "mouse"}) {
    const Option* o = findOption(id);
    const char* e = o && o->env ? env(o->env) : nullptr;
    if(!e) continue;
    g.prof.set(id, o->type == OType::Bool ? ((e[0] == '0') == o->invert ? "1" : "0") : e);
  }
  if(const char* e = env("KESTREL_NETPLAY_RELAY")) net.relay = e;
}

auto relaunchPending() -> bool { return g.relaunch; }

auto doRelaunch() -> void {
  if(!g.relaunch) return;
  g.relaunch = false;
  std::vector<std::pair<std::string, std::string>> env;
  std::vector<std::string> args, extra;
  toEnv(g.prof, env, extra);
  const std::string profile = profilePath();
  std::string rom = g.prof.get("rom");
  if(rom.empty()) rom = g.hk.rom;
  // Entorno limpio: una variable heredada taparia lo que se acaba de elegir en el menu.
  std::vector<std::string> old;
  for(char** e = environ; *e; e++)
    if(!std::strncmp(*e, "KESTREL_", 8)) old.push_back(std::string(*e, std::strcspn(*e, "=")));
  for(const auto& n : old) unsetenv(n.c_str());
  for(const auto& e : env) setenv(e.first.c_str(), e.second.c_str(), 1);
  setenv("KESTREL_PROFILE", profile.c_str(), 1);
  args.push_back(rom);
  args.insert(args.end(), extra.begin(), extra.end());
  relaunchSelf(args);
}

auto libraryOpen() -> bool { return lib.open; }

auto pickRomLibrary(void*) -> std::string {
  if(g.ctx) return {};
  if(!glfwInit()) { std::fprintf(stderr, "[ui] no hay sesion grafica para abrir la biblioteca\n"); return {}; }
  GLFWwindow* win = overlay::createGlWindow(960, 640, "kestrel64 - Biblioteca", nullptr);
  if(!win || !overlay::initGl(win)) {
    std::fprintf(stderr, "[ui] la biblioteca necesita OpenGL 3; indica la ROM en la linea de ordenes\n");
    if(win) glfwDestroyWindow(win);
    glfwTerminate();
    return {};
  }
  g.prof = loadProfile();
  openLibrary();
  std::string pick;
  while(pick.empty() && !glfwWindowShouldClose(win)) {
    glfwWaitEventsTimeout(0.05);
    ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    ImGui_ImplOpenGL3_NewFrame();
    ImGui_ImplGlfw_NewFrame();
    ImGui::NewFrame();
    drawLibrary(true);
    if(drawCard()) chooseRom(cardDlg.rom);
    drawBrowser();
    drawToast();
    ImGui::Render();
    g.frame = true;
    overlay::presentGl(nullptr, 0, 0, 0, 0, 0, 0, false);
    pick = lib.pick;
  }
  if(!pick.empty()) { g.prof.set("rom", pick); save(); }
  lib.open = false; lib.pick.clear(); cardDlg.open = false;
  overlay::shutdown();
  glfwDestroyWindow(win);
  glfwTerminate();
  return pick;
}

namespace card {
auto showCard(const std::string& rom, void*, bool canPlay) -> bool {
  if(g.ctx) openCard(rom, canPlay);
  return false;
}
auto cardOpen() -> bool { return cardDlg.open; }
}  // namespace card

}  // namespace kestrel::ui

#endif  // !_WIN32
