// ComfyUI launcher: starts the local ComfyUI server (when it does not run yet), waits until it answers, lists the
// models it sees and opens its page in the browser. The server keeps running when this window closes.
//
// Build (MinGW): g++ -O2 -static -o ComfyUI.exe tools/comfyui_launcher.cpp -lws2_32 -lshell32
//
// When the local LLM (llm.exe) runs, both share the iGPU memory: ComfyUI then starts with a reserve and unloads its
// models after each job (the settings of run_llm_shared.bat).
#include <winsock2.h>
#include <windows.h>
#include <shellapi.h>
#include <tlhelp32.h>

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace {

const char * ROOT = "C:\\AI\\ComfyUI_windows_portable";
const char * LOG = "C:\\AI\\comfyui.log";
const char * URL = "http://127.0.0.1:8188";
const int PORT = 8188;
const int READY_TIMEOUT_S = 300;

// The body of a GET on the local server; empty when it does not answer.
std::string http_get(const std::string & path) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return "";
    DWORD timeout_ms = 3000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&timeout_ms), sizeof timeout_ms);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(PORT);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    std::string out;
    if (connect(s, reinterpret_cast<sockaddr *>(&a), sizeof a) == 0) {
        const std::string req = "GET " + path + " HTTP/1.0\r\nHost: 127.0.0.1\r\n\r\n";
        send(s, req.c_str(), int(req.size()), 0);
        char buf[8192];
        for (int n; (n = recv(s, buf, sizeof buf, 0)) > 0;) out.append(buf, size_t(n));
    }
    closesocket(s);
    const size_t body = out.find("\r\n\r\n");
    if (out.compare(0, 12, "HTTP/1.1 200") != 0 && out.compare(0, 12, "HTTP/1.0 200") != 0) return "";
    return body == std::string::npos ? "" : out.substr(body + 4);
}

bool llm_runs() {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32 e{};
    e.dwSize = sizeof e;
    bool found = false;
    for (BOOL ok = Process32First(snap, &e); ok && !found; ok = Process32Next(snap, &e))
        found = _stricmp(e.szExeFile, "llm.exe") == 0;
    CloseHandle(snap);
    return found;
}

bool start_server(bool shared) {
    SetEnvironmentVariableA("UR_L0_ENABLE_RELAXED_ALLOCATION_LIMITS", "1");
    SetEnvironmentVariableA("SYCL_CACHE_PERSISTENT", "1");
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE log = CreateFileA(LOG, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, CREATE_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    std::string cmd = std::string("\"") + ROOT + "\\python_embeded\\python.exe\" -s ComfyUI\\main.py "
                      "--windows-standalone-build --listen 127.0.0.1 --port " + std::to_string(PORT) +
                      " --disable-auto-launch";
    if (shared) cmd += " --reserve-vram 32 --disable-smart-memory";
    STARTUPINFOA si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nullptr;
    si.hStdOutput = log;
    si.hStdError = log;
    PROCESS_INFORMATION pi{};
    std::vector<char> line(cmd.begin(), cmd.end());
    line.push_back('\0');
    // No window of its own, and not in this console's group: closing this window does not stop the server.
    const BOOL ok = CreateProcessA(nullptr, line.data(), nullptr, nullptr, TRUE,
                                   CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP | DETACHED_PROCESS, nullptr, ROOT, &si, &pi);
    if (log != INVALID_HANDLE_VALUE) CloseHandle(log);
    if (!ok) return false;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

// The model file names of 1 ComfyUI folder (the JSON list of /models/<folder>).
std::vector<std::string> models(const std::string & folder) {
    std::vector<std::string> out;
    const std::string body = http_get("/models/" + folder);
    for (size_t i = body.find('"'); i != std::string::npos; i = body.find('"', i + 1)) {
        const size_t end = body.find('"', i + 1);
        if (end == std::string::npos) break;
        out.push_back(body.substr(i + 1, end - i - 1));
        i = end;
    }
    return out;
}

void show_log_tail() {
    FILE * f = std::fopen(LOG, "rb");
    if (!f) return;
    std::fseek(f, 0, SEEK_END);
    const long size = std::ftell(f);
    std::fseek(f, size > 3000 ? size - 3000 : 0, SEEK_SET);
    char buf[3001];
    const size_t n = std::fread(buf, 1, 3000, f);
    buf[n] = '\0';
    std::fclose(f);
    std::printf("\n--- end of %s ---\n%s\n", LOG, buf);
}

void pause_exit(int code) {
    std::printf("\nPress Enter to close this window.");
    std::getchar();
    std::exit(code);
}

}  // namespace

int main() {
    SetConsoleTitleA("ComfyUI launcher");
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);

    if (!http_get("/system_stats").empty()) {
        std::printf("ComfyUI already runs at %s\n", URL);
    } else {
        const bool shared = llm_runs();
        std::printf("Starting ComfyUI (%s)...\n",
                    shared ? "the local LLM runs: shared-memory settings" : "full memory");
        if (!start_server(shared)) {
            std::printf("Could not start %s\\python_embeded\\python.exe (error %lu).\n", ROOT, GetLastError());
            pause_exit(1);
        }
        int waited = 0;
        for (; waited < READY_TIMEOUT_S && http_get("/system_stats").empty(); waited += 2) {
            Sleep(2000);
            std::printf("\r  waiting for the server: %d s", waited + 2);
        }
        std::printf("\n");
        if (waited >= READY_TIMEOUT_S) {
            std::printf("ComfyUI did not answer within %d s.\n", READY_TIMEOUT_S);
            show_log_tail();
            pause_exit(1);
        }
        std::printf("ComfyUI is ready at %s (log: %s)\n", URL, LOG);
    }

    std::printf("\nModels:\n");
    for (const char * folder : {"checkpoints", "diffusion_models", "text_encoders", "vae", "loras", "clip_vision",
                                "latent_upscale_models", "background_removal"}) {
        const auto list = models(folder);
        if (list.empty()) continue;
        std::printf("  %s:\n", folder);
        for (const auto & m : list) std::printf("    %s\n", m.c_str());
    }

    ShellExecuteA(nullptr, "open", URL, nullptr, nullptr, SW_SHOWNORMAL);
    std::printf("\nThe page is open in your browser. The server keeps running when this window closes.\n"
                "This window closes in 15 s.\n");
    Sleep(15000);
    WSACleanup();
    return 0;
}
