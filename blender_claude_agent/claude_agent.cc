/* claude_agent.cc
 *
 * Loaded into Blender's own process via DYLD_INSERT_LIBRARIES. On load, starts a
 * background HTTP server on 127.0.0.1 (OS-assigned port) that accepts mouse/keyboard
 * commands and injects them directly into GHOST's own event queue via pushEvent().
 *
 * This never touches macOS's system-wide cursor or HID event stream: events are
 * synthesized as GHOST_EventCursor/GHOST_EventButton/GHOST_EventKey objects and pushed
 * straight into the same GHOST_System instance Blender's own window backend uses, so
 * only this Blender process ever sees them.
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>

#include "GHOST_Event.hh"
#include "GHOST_ISystem.hh"
#include "GHOST_Types.hh"
#include "intern/GHOST_EventButton.hh"
#include "intern/GHOST_EventCursor.hh"
#include "intern/GHOST_EventKey.hh"
#include "intern/GHOST_System.hh"
#include "intern/GHOST_WindowManager.hh"

namespace {

/* Serializes access to GHOST from our HTTP handler thread; GHOST itself expects to be
 * driven from Blender's main thread, but pushEvent() only appends to a queue drained by
 * the main loop, so cross-thread pushes are safe as long as they don't race each other. */
std::mutex g_ghost_mutex;

uint64_t now_ms()
{
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
}

GHOST_System *active_system()
{
  GHOST_ISystem *sys = GHOST_ISystem::getSystem();
  return static_cast<GHOST_System *>(sys);
}

GHOST_IWindow *active_window(GHOST_System *system)
{
  if (!system) {
    return nullptr;
  }
  return system->getWindowManager()->getActiveWindow();
}

const std::unordered_map<std::string, GHOST_TKey> &key_table()
{
  static const std::unordered_map<std::string, GHOST_TKey> table = {
      {"a", GHOST_kKeyA},       {"b", GHOST_kKeyB},       {"c", GHOST_kKeyC},
      {"d", GHOST_kKeyD},       {"e", GHOST_kKeyE},       {"f", GHOST_kKeyF},
      {"g", GHOST_kKeyG},       {"h", GHOST_kKeyH},       {"i", GHOST_kKeyI},
      {"j", GHOST_kKeyJ},       {"k", GHOST_kKeyK},       {"l", GHOST_kKeyL},
      {"m", GHOST_kKeyM},       {"n", GHOST_kKeyN},       {"o", GHOST_kKeyO},
      {"p", GHOST_kKeyP},       {"q", GHOST_kKeyQ},       {"r", GHOST_kKeyR},
      {"s", GHOST_kKeyS},       {"t", GHOST_kKeyT},       {"u", GHOST_kKeyU},
      {"v", GHOST_kKeyV},       {"w", GHOST_kKeyW},       {"x", GHOST_kKeyX},
      {"y", GHOST_kKeyY},       {"z", GHOST_kKeyZ},       {"0", GHOST_kKey0},
      {"1", GHOST_kKey1},       {"2", GHOST_kKey2},       {"3", GHOST_kKey3},
      {"4", GHOST_kKey4},       {"5", GHOST_kKey5},       {"6", GHOST_kKey6},
      {"7", GHOST_kKey7},       {"8", GHOST_kKey8},       {"9", GHOST_kKey9},
      {"escape", GHOST_kKeyEsc}, {"return", GHOST_kKeyEnter}, {"enter", GHOST_kKeyEnter},
      {"space", GHOST_kKeySpace}, {"tab", GHOST_kKeyTab}, {"backspace", GHOST_kKeyBackSpace},
      {"delete", GHOST_kKeyDelete}, {"left", GHOST_kKeyLeftArrow},
      {"right", GHOST_kKeyRightArrow}, {"up", GHOST_kKeyUpArrow}, {"down", GHOST_kKeyDownArrow},
      {"shift", GHOST_kKeyLeftShift}, {"control", GHOST_kKeyLeftControl},
      {"alt", GHOST_kKeyLeftAlt}, {"command", GHOST_kKeyLeftOS},
  };
  return table;
}

/* --- Command handlers ------------------------------------------------- */

std::string handle_mouse_move(int x, int y)
{
  std::lock_guard<std::mutex> lock(g_ghost_mutex);
  GHOST_System *system = active_system();
  GHOST_IWindow *window = active_window(system);
  if (!system || !window) {
    return "no active window";
  }
  int32_t screen_x, screen_y;
  window->clientToScreen(x, y, screen_x, screen_y);
  system->pushEvent(std::make_unique<GHOST_EventCursor>(
      now_ms(), GHOST_kEventCursorMove, window, screen_x, screen_y, GHOST_TABLET_DATA_NONE));
  return "ok";
}

std::string handle_mouse_button(const std::string &button, const std::string &action)
{
  std::lock_guard<std::mutex> lock(g_ghost_mutex);
  GHOST_System *system = active_system();
  GHOST_IWindow *window = active_window(system);
  if (!system || !window) {
    return "no active window";
  }
  GHOST_TButton btn = GHOST_kButtonMaskLeft;
  if (button == "right") {
    btn = GHOST_kButtonMaskRight;
  }
  else if (button == "middle") {
    btn = GHOST_kButtonMaskMiddle;
  }
  GHOST_TEventType type = (action == "up") ? GHOST_kEventButtonUp : GHOST_kEventButtonDown;
  system->pushEvent(
      std::make_unique<GHOST_EventButton>(now_ms(), type, window, btn, GHOST_TABLET_DATA_NONE));
  return "ok";
}

std::string handle_key(const std::string &key_name, const std::string &action)
{
  std::lock_guard<std::mutex> lock(g_ghost_mutex);
  GHOST_System *system = active_system();
  GHOST_IWindow *window = active_window(system);
  if (!system || !window) {
    return "no active window";
  }
  const auto &table = key_table();
  auto it = table.find(key_name);
  if (it == table.end()) {
    return "unknown key: " + key_name;
  }
  GHOST_TEventType type = (action == "up") ? GHOST_kEventKeyUp : GHOST_kEventKeyDown;
  system->pushEvent(
      std::make_unique<GHOST_EventKey>(now_ms(), type, window, it->second, false));
  return "ok";
}

/* --- Minimal HTTP/1.0 server -------------------------------------------
 * GET-only, query-string args, single-threaded accept loop. Blender's own
 * process is the only intended client scope (127.0.0.1, ephemeral port). */

std::unordered_map<std::string, std::string> parse_query(const std::string &query)
{
  std::unordered_map<std::string, std::string> params;
  std::istringstream stream(query);
  std::string pair;
  while (std::getline(stream, pair, '&')) {
    size_t eq = pair.find('=');
    if (eq == std::string::npos) {
      continue;
    }
    params[pair.substr(0, eq)] = pair.substr(eq + 1);
  }
  return params;
}

void handle_connection(int client_fd)
{
  char buf[4096];
  ssize_t n = read(client_fd, buf, sizeof(buf) - 1);
  if (n <= 0) {
    close(client_fd);
    return;
  }
  buf[n] = '\0';

  std::string request(buf);
  size_t path_start = request.find(' ') + 1;
  size_t path_end = request.find(' ', path_start);
  std::string target = request.substr(path_start, path_end - path_start);

  size_t query_pos = target.find('?');
  std::string path = target.substr(0, query_pos);
  std::string query = (query_pos == std::string::npos) ? "" : target.substr(query_pos + 1);
  auto params = parse_query(query);

  std::string body;
  if (path == "/ping") {
    body = "ok";
  }
  else if (path == "/mouse/move") {
    body = handle_mouse_move(atoi(params["x"].c_str()), atoi(params["y"].c_str()));
  }
  else if (path == "/mouse/button") {
    body = handle_mouse_button(params["button"], params["action"]);
  }
  else if (path == "/key") {
    body = handle_key(params["key"], params["action"]);
  }
  else {
    body = "unknown endpoint";
  }

  std::ostringstream response;
  response << "HTTP/1.0 200 OK\r\nContent-Type: text/plain\r\nContent-Length: " << body.size()
           << "\r\nConnection: close\r\n\r\n"
           << body;
  std::string response_str = response.str();
  write(client_fd, response_str.data(), response_str.size());
  close(client_fd);
}

void server_loop(int server_fd)
{
  while (true) {
    int client_fd = accept(server_fd, nullptr, nullptr);
    if (client_fd < 0) {
      continue;
    }
    handle_connection(client_fd);
  }
}

void write_port_file(int port)
{
  std::string path = "/tmp/claude_dylib_" + std::to_string(getpid()) + ".port";
  FILE *f = fopen(path.c_str(), "w");
  if (!f) {
    return;
  }
  fprintf(f, "%d", port);
  fclose(f);
}

void start_server()
{
  int server_fd = socket(AF_INET, SOCK_STREAM, 0);
  if (server_fd < 0) {
    return;
  }
  int opt = 1;
  setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0; /* let the OS assign an ephemeral free port */

  if (bind(server_fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
    close(server_fd);
    return;
  }
  socklen_t addr_len = sizeof(addr);
  getsockname(server_fd, reinterpret_cast<sockaddr *>(&addr), &addr_len);
  int port = ntohs(addr.sin_port);
  write_port_file(port);

  if (listen(server_fd, 8) != 0) {
    close(server_fd);
    return;
  }

  std::thread(server_loop, server_fd).detach();
}

} /* namespace */

__attribute__((constructor)) static void claude_agent_init()
{
  /* Runs on dylib load (process start, since DYLD_INSERT_LIBRARIES loads before main()).
   * GHOST itself isn't initialized yet at this point, so defer starting the server briefly
   * to let Blender's own startup create the GHOST_System and main window first. */
  std::thread([]() {
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    start_server();
  }).detach();
}
