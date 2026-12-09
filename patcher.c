#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <stdbool.h>
#include <sys/stat.h>

#include "miniz.h"

#ifdef _WIN32
#include <direct.h>
#include <conio.h>
#include <windows.h>
#include <winhttp.h>
#pragma comment(lib, "winhttp.lib")
#define POPEN _popen
#define PCLOSE _pclose
#define MKDIR(dir) _mkdir(dir)
#define STRNCASECMP _strnicmp
#else
#include <unistd.h>
#define POPEN popen
#define PCLOSE pclose
#define MKDIR(dir) mkdir(dir, 0755)
#define STRNCASECMP strncasecmp
#endif

typedef struct {
    char rel_path[512];
    uint16_t method;
    uint32_t expected_crc;
    uint32_t comp_size;
    uint32_t uncomp_size;
    uint64_t fetch_start;
    uint64_t fetch_end;
} PatchTask;

bool use_winhttp = false;
#ifdef _WIN32

uint8_t* winhttp_request(const char* method, const char* url, const char* headers,
                         const char* body, size_t* out_len, uint64_t* out_content_len, bool* out_range_ok) {
    wchar_t wurl[1024], whost[256], wpath[768], wmethod[16], wheaders[512];
    MultiByteToWideChar(CP_UTF8, 0, url, -1, wurl, 1024);
    MultiByteToWideChar(CP_UTF8, 0, method, -1, wmethod, 16);

    URL_COMPONENTS uc = { sizeof(uc) };
    uc.lpszHostName = whost; uc.dwHostNameLength = 256;
    uc.lpszUrlPath = wpath; uc.dwUrlPathLength = 768;
    if (!WinHttpCrackUrl(wurl, 0, 0, &uc)) return NULL;

    HINTERNET hSession = WinHttpOpen(L"GGAU/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, NULL, NULL, 0);
    if (!hSession) return NULL;
    HINTERNET hConnect = WinHttpConnect(hSession, whost, uc.nPort, 0);
    if (!hConnect) { WinHttpCloseHandle(hSession); return NULL; }

    DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hRequest = WinHttpOpenRequest(hConnect, wmethod, wpath, NULL, NULL, NULL, flags);
    if (!hRequest) { WinHttpCloseHandle(hConnect); WinHttpCloseHandle(hSession); return NULL; }

    if (headers) {
        MultiByteToWideChar(CP_UTF8, 0, headers, -1, wheaders, 512);
        WinHttpAddRequestHeaders(hRequest, wheaders, -1L, WINHTTP_ADDREQ_FLAG_ADD);
    }

    DWORD body_len = body ? (DWORD)strlen(body) : 0;
    BOOL ok = WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0, (LPVOID)body, body_len, body_len, 0) &&
              WinHttpReceiveResponse(hRequest, NULL);

    uint8_t* buf = NULL;
    size_t len = 0, cap = 65536;

    if (ok) {
        if (out_content_len) {
            wchar_t cl_buf[64]; DWORD sz = sizeof(cl_buf);
            if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_CONTENT_LENGTH, NULL, cl_buf, &sz, NULL))
                *out_content_len = _wcstoui64(cl_buf, NULL, 10);
        }
        if (out_range_ok) {
            wchar_t ar_buf[64]; DWORD sz = sizeof(ar_buf);
            if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_ACCEPT_RANGES, NULL, ar_buf, &sz, NULL) && wcsstr(ar_buf, L"bytes"))
                *out_range_ok = true;
        }
        if (strcmp(method, "HEAD") != 0) {
            buf = (uint8_t*)malloc(cap);
            DWORD avail = 0, read_bytes = 0;
            while (buf && WinHttpQueryDataAvailable(hRequest, &avail) && avail > 0) {
                if (len + avail + 1 > cap) {
                    cap = (len + avail + 1) * 2;
                    uint8_t* nb = (uint8_t*)realloc(buf, cap);
                    if (!nb) { free(buf); buf = NULL; break; }
                    buf = nb;
                }
                if (!WinHttpReadData(hRequest, buf + len, avail, &read_bytes)) break;
                len += read_bytes;
            }
            if (buf) buf[len] = '\0';
        }
    }

    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    if (out_len) *out_len = len;
    return buf;
}
#endif

// Рекурсивное создание директорий для пути вида "dir1/dir2/file.ext"
void ensure_parent_dirs(const char *filepath) {
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", filepath);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/' || *p == '\\') {
            char saved = *p;
            *p = '\0';
            MKDIR(tmp);
            *p = saved;
        }
    }
}

// Расчёт CRC32 и размера локального файла
bool get_local_file_info(const char *filepath, uint32_t *out_crc, uint64_t *out_size) {
    FILE *f = fopen(filepath, "rb");
    if (!f) return false;

    uint32_t crc = MZ_CRC32_INIT;
    uint8_t buf[65536];
    size_t n;
    uint64_t total = 0;

    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        crc = mz_crc32(crc, buf, n);
        total += n;
    }
    fclose(f);
    *out_crc = crc;
    *out_size = total;
    return true;
}

// Выполнение команды через системный curl и чтение бинарного ответа в буфер
uint8_t* run_curl_binary(const char *cmd, size_t *out_len) {
    FILE *pipe = POPEN(cmd, "rb");
    if (!pipe) return NULL;

    size_t cap = 65536;
    size_t len = 0;
    uint8_t *data = (uint8_t*)malloc(cap);
    if (!data) { PCLOSE(pipe); return NULL; }

    uint8_t tmp[16384];
    size_t n;
    while ((n = fread(tmp, 1, sizeof(tmp), pipe)) > 0) {
        if (len + n + 1 > cap) {
            cap = (len + n + 1) * 2;
            uint8_t *new_data = (uint8_t*)realloc(data, cap);
            if (!new_data) { free(data); PCLOSE(pipe); return NULL; }
            data = new_data;
        }
        memcpy(data + len, tmp, n);
        len += n;
    }
    PCLOSE(pipe);
    data[len] = '\0';
    *out_len = len;
    return data;
}

// 1. Получение актуальной ссылки windows_url с API EROLABS
bool fetch_windows_zip_url(const char *game_id, char *out_url, size_t max_url_len) {
    size_t json_len = 0;
    uint8_t *json = NULL;

#ifdef _WIN32
    if (use_winhttp) {
        char api_url[128], post_data[64];
        snprintf(api_url, sizeof(api_url), "https://www.%s.%s/api/getSingleHGame", "ero-labs", "com");
        snprintf(post_data, sizeof(post_data), "lang=en&id=%s", game_id);
        json = winhttp_request("POST", api_url, "Content-Type: application/x-www-form-urlencoded\r\n",
                               post_data, &json_len, NULL, NULL);
    } else
#endif
    {
        char cmd[512];
        snprintf(cmd, sizeof(cmd),
                 "curl -sX POST \"https://www.%s.%s/api/getSingleHGame\" -d \"lang=en&id=%s\"",
                 "ero-labs", "com", game_id);
        json = run_curl_binary(cmd, &json_len);
    }

    if (!json || json_len == 0) return false;

    const char *key = "\"windows_url\":\"";
    char *pos = strstr((char*)json, key);
    if (!pos) {
        free(json);
        return false;
    }

    pos += strlen(key);
    size_t out_idx = 0;
    while (*pos && *pos != '"' && out_idx < max_url_len - 1) {
        // Убираем экранирование JSON "\/" -> "/"
        if (*pos == '\\' && *(pos + 1) == '/') {
            pos++;
        }
        out_url[out_idx++] = *pos++;
    }
    out_url[out_idx] = '\0';
    free(json);
    return (out_idx > 10);
}

// 2. Проверка размера архива и поддержки Range-запросов
bool check_remote_zip(const char *url, uint64_t *content_length, bool *supports_range) {
#ifdef _WIN32
    if (use_winhttp) {
        *content_length = 0;
        *supports_range = false;
        uint8_t* dummy = winhttp_request("HEAD", url, NULL, NULL, NULL, content_length, supports_range);
        free(dummy);
        return (*content_length > 0);
    }
#endif
    char cmd[1024];
    snprintf(cmd, sizeof(cmd), "curl -sIL \"%s\"", url);
    FILE *pipe = POPEN(cmd, "r");
    if (!pipe) return false;

    char line[512];
    *content_length = 0;
    *supports_range = false;

    while (fgets(line, sizeof(line), pipe)) {
        if (STRNCASECMP(line, "content-length:", 15) == 0) {
            *content_length = strtoull(line + 15, NULL, 10);
        } else if (STRNCASECMP(line, "accept-ranges:", 14) == 0 && strstr(line, "bytes")) {
            *supports_range = true;
        }
    }
    PCLOSE(pipe);
    return (*content_length > 0);
}

// 3. Скачивание байтового диапазона по HTTP Range
uint8_t* fetch_http_range(const char *url, uint64_t start, uint64_t end, bool from_tail, size_t *out_len) {
#ifdef _WIN32
    if (use_winhttp) {
        char hdr[128];
        if (from_tail) {
            snprintf(hdr, sizeof(hdr), "Range: bytes=-%llu\r\n", (unsigned long long)end);
        }
        else {
            snprintf(hdr, sizeof(hdr), "Range: bytes=%llu-%llu\r\n",
                (unsigned long long)start, (unsigned long long)end);
        }
        return winhttp_request("GET", url, hdr, NULL, out_len, NULL, NULL);
    }
#endif
    char cmd[1024];
    if (from_tail) {
        snprintf(cmd, sizeof(cmd), "curl -sL -r -%llu \"%s\"", (unsigned long long)end, url);
    } else {
        snprintf(cmd, sizeof(cmd), "curl -sL -r %llu-%llu \"%s\"",
                 (unsigned long long)start, (unsigned long long)end, url);
    }
    return run_curl_binary(cmd, out_len);
}

int InstallCheck() {
    struct stat st;
    bool game_found = (stat("muv_luv_girlsgardenx_cl_Data", &st) == 0 && (st.st_mode & S_IFDIR)) ||
        (stat("muv_luv_girlsgarden_cl_Data", &st) == 0 && (st.st_mode & S_IFDIR));

    if (!game_found) {
        printf("\n[!] Game folder not found in current directory.\n");
        printf("    Do you want to install the full game here? [Y/N]: ");
        int ch = getchar();
        if (ch != 'y' && ch != 'Y') {
            printf("Installation cancelled.\n");
            return 2;
        }
        // Очищаем остаток строки в буфере ввода, чтобы не сработало ожидание в конце main()
        while (ch != '\n' && ch != EOF) ch = getchar();
    }
    return 0;
}

int run_patcher(void) {
    int startCheck = InstallCheck();
    if (startCheck != 0)
        return startCheck;

    const char* GAME_ID = "283"; // Muv-Luv Girls Garden X
    char zip_url[1024] = { 0 };

#ifdef _WIN32
    if (system("curl --version >nul 2>&1") != 0) {
        use_winhttp = true;
    }
#endif

    printf("[1/4] Fetching latest client URL from EROLABS (ID: %s)...\n", GAME_ID);
    if (!fetch_windows_zip_url(GAME_ID, zip_url, sizeof(zip_url))) {
        printf("Error: Failed to retrieve archive URL from API.\n");
        return 1;
    }
    printf("Found URL: %s\n", zip_url);

    uint64_t total_size = 0;
    bool range_ok = false;
    printf("[2/4] Checking file on CDN...\n");
    if (!check_remote_zip(zip_url, &total_size, &range_ok)) {
        printf("Error: CDN unreachable or file unavailable.\n");
        return 1;
    }
    printf("Archive size: %.2f MB | Range supported: %s\n",
        total_size / (1024.0 * 1024.0), range_ok ? "YES" : "NO");

    if (!range_ok) {
        printf("Error: Server does not support HTTP Range requests.\n");
        return 1;
    }

    printf("[3/4] Reading ZIP Central Directory...\n");
    size_t tail_len = 0;
    uint8_t* tail_data = fetch_http_range(zip_url, 0, 65536, true, &tail_len);
    if (!tail_data || tail_len < 22) {
        printf("Error: Failed to download archive tail.\n");
        return 1;
    }

    int eocd_offset = -1;
    for (int i = (int)tail_len - 22; i >= 0; i--) {
        if (tail_data[i] == 0x50 && tail_data[i + 1] == 0x4b &&
            tail_data[i + 2] == 0x05 && tail_data[i + 3] == 0x06) {
            eocd_offset = i;
            break;
        }
    }

    if (eocd_offset < 0) {
        printf("Error: EOCD signature not found.\n");
        free(tail_data);
        return 1;
    }

    uint16_t num_entries = *(uint16_t*)(tail_data + eocd_offset + 10);
    uint32_t cd_size = *(uint32_t*)(tail_data + eocd_offset + 12);
    uint32_t cd_offset = *(uint32_t*)(tail_data + eocd_offset + 16);

    uint8_t* cd_buf = NULL;
    uint8_t* cd_alloc = NULL;
    uint64_t tail_start = total_size - tail_len;

    if (cd_offset >= tail_start && (cd_offset - tail_start + cd_size) <= tail_len) {
        cd_buf = tail_data + (cd_offset - tail_start);
    }
    else {
        size_t cd_len = 0;
        cd_alloc = fetch_http_range(zip_url, cd_offset, cd_offset + cd_size - 1, false, &cd_len);
        cd_buf = cd_alloc;
    }

    if (!cd_buf) {
        printf("Error: Failed to load Central Directory.\n");
        free(tail_data);
        return 1;
    }

    // Определяем, упакованы ли все файлы в одну общую корневую папку внутри ZIP
    char root_prefix[256] = { 0 };
    if (num_entries > 0 && *(uint32_t*)cd_buf == 0x02014b50) {
        uint16_t first_name_len = *(uint16_t*)(cd_buf + 28);
        char first_name[512] = { 0 };
        memcpy(first_name, cd_buf + 46, first_name_len < 511 ? first_name_len : 511);
        char* slash = strchr(first_name, '/');
        if (slash) {
            size_t pref_len = (slash - first_name) + 1;
            // Проверяем, что исполняемый файл не лежит в корне без папки
            if (strstr(first_name, ".exe") == NULL && pref_len < sizeof(root_prefix)) {
                memcpy(root_prefix, first_name, pref_len);
                root_prefix[pref_len] = '\0';
            }
        }
    }
    size_t root_prefix_len = strlen(root_prefix);

    printf("[4/4] Verifying and patching (%u entries in archive)...\n", num_entries);
    size_t pos = 0;
    uint64_t downloaded_bytes = 0;
    uint32_t updated_files = 0;

    // Проверяем, используется ли в текущей папке имя без "x"
    bool use_no_x_name = false;
    FILE* test_exe = fopen("muv_luv_girlsgarden_cl.exe", "rb");
    if (test_exe) {
        fclose(test_exe);
        use_no_x_name = true;
    }

    PatchTask* tasks = (PatchTask*)calloc(num_entries, sizeof(PatchTask));
    uint32_t task_count = 0;

    for (uint16_t i = 0; i < num_entries; i++) {
        if (pos + 46 > cd_size || *(uint32_t*)(cd_buf + pos) != 0x02014b50) break;

        uint16_t method = *(uint16_t*)(cd_buf + pos + 10);
        uint32_t expected_crc = *(uint32_t*)(cd_buf + pos + 16);
        uint32_t comp_size = *(uint32_t*)(cd_buf + pos + 20);
        uint32_t uncomp_size = *(uint32_t*)(cd_buf + pos + 24);
        uint16_t name_len = *(uint16_t*)(cd_buf + pos + 28);
        uint16_t extra_len = *(uint16_t*)(cd_buf + pos + 30);
        uint16_t comment_len = *(uint16_t*)(cd_buf + pos + 32);
        uint32_t local_hdr_off = *(uint32_t*)(cd_buf + pos + 42);

        char raw_name[512] = { 0 };
        size_t copy_len = name_len < sizeof(raw_name) - 1 ? name_len : sizeof(raw_name) - 1;
        memcpy(raw_name, cd_buf + pos + 46, copy_len);
        pos += 46 + name_len + extra_len + comment_len;

        const char* rel_path = raw_name;
        if (root_prefix_len > 0 && strncmp(raw_name, root_prefix, root_prefix_len) == 0) {
            rel_path += root_prefix_len;
        }

        char mapped_path[512];
        if (use_no_x_name) {
            const char* hit = strstr(rel_path, "muv_luv_girlsgardenx_cl");
            if (hit) {
                size_t prefix_len = hit - rel_path;
                snprintf(mapped_path, sizeof(mapped_path), "%.*smuv_luv_girlsgarden_cl%s",
                    (int)prefix_len, rel_path, hit + strlen("muv_luv_girlsgardenx_cl"));
                rel_path = mapped_path;
            }
        }

        char norm_path[512];
        snprintf(norm_path, sizeof(norm_path), "%s", rel_path);
        for (char* p = norm_path; *p; p++) {
            if (*p == '\\') *p = '/';
        }
        rel_path = norm_path;

        size_t rel_len = strlen(rel_path);
        if (rel_len == 0 || rel_path[rel_len - 1] == '/') continue;

        bool is_neko = (strstr(rel_path, ".neko") != NULL);
        uint32_t local_crc = 0;
        uint64_t local_size = 0;
        bool exists = get_local_file_info(rel_path, &local_crc, &local_size);

        if (is_neko) {
            //printf("[DEBUG NEKO] path='%s' exists=%d\n", rel_path, exists);
        }

        if (exists) {
            if (is_neko) continue;
            if (local_crc == expected_crc && local_size == uncomp_size) continue;
        }

        PatchTask* t = &tasks[task_count++];
        snprintf(t->rel_path, sizeof(t->rel_path), "%s", rel_path);
        t->method = method;
        t->expected_crc = expected_crc;
        t->comp_size = comp_size;
        t->uncomp_size = uncomp_size;
        t->fetch_start = local_hdr_off;
        t->fetch_end = (uint64_t)local_hdr_off + 30 + name_len + extra_len + comp_size + 256;
        if (t->fetch_end >= total_size) t->fetch_end = total_size - 1;
    }

    if (task_count == 0) {
        printf("All files are up to date!\n");
    }
    else {
        FILE* cfg = fopen("ggau_dl.cfg", "w");
        if (!cfg) {
            printf("Error: Cannot create temp config file.\n");
            free(tasks);
            free(cd_alloc);
            free(tail_data);
            return 1;
        }
        fprintf(cfg, "silent\nlocation\n");
        for (uint32_t i = 0; i < task_count; i++) {
            if (i > 0) fprintf(cfg, "next\n");
            fprintf(cfg, "url = \"%s\"\nrange = \"%llu-%llu\"\n",
                zip_url,
                (unsigned long long)tasks[i].fetch_start,
                (unsigned long long)tasks[i].fetch_end);
        }
        fclose(cfg);
    }
    if (task_count > 0) {
        FILE* pipe = NULL;
        if (!use_winhttp) {
            pipe = POPEN("curl -K ggau_dl.cfg", "rb");
            if (!pipe) {
                printf("Error: Failed to start curl.\n");
                remove("ggau_dl.cfg");
                free(tasks); free(cd_alloc); free(tail_data);
                return 1;
            }
        }

        for (uint32_t i = 0; i < task_count; i++) {
            PatchTask* t = &tasks[i];
            size_t expected_chunk = (size_t)(t->fetch_end - t->fetch_start + 1);

            printf("  [%u/%u] %s (%.2f MB)... ",
                i + 1, task_count, t->rel_path, t->comp_size / (1024.0 * 1024.0));
            fflush(stdout);

            uint8_t* chunk = NULL;
            size_t total_read = 0;

#ifdef _WIN32
            if (use_winhttp) {
                chunk = fetch_http_range(zip_url, t->fetch_start, t->fetch_end, false, &total_read);
            }
            else
#endif
            {
                chunk = (uint8_t*)malloc(expected_chunk);
                if (!chunk) { printf("OUT OF MEMORY!\n"); break; }
                while (total_read < expected_chunk) {
                    size_t n = fread(chunk + total_read, 1, expected_chunk - total_read, pipe);
                    if (n == 0) break;
                    total_read += n;
                }
            }

            if (total_read < 30 || *(uint32_t*)chunk != 0x04034b50) {
                printf("DOWNLOAD FAILED (read %zu/%zu)!\n", total_read, expected_chunk);
                free(chunk);
                break;
            }

            uint16_t lfh_name_len = *(uint16_t*)(chunk + 26);
            uint16_t lfh_extra_len = *(uint16_t*)(chunk + 28);
            uint8_t* comp_data = chunk + 30 + lfh_name_len + lfh_extra_len;

            ensure_parent_dirs(t->rel_path);
            FILE* out = fopen(t->rel_path, "wb");
            if (!out) {
                printf("DISK WRITE ERROR!\n");
                free(chunk);
                continue;
            }

            bool ok = false;
            if (t->method == 0) {
                fwrite(comp_data, 1, t->uncomp_size, out);
                ok = true;
            }
            else if (t->method == 8) {
                size_t decomp_len = 0;
                void* decomp_data = tinfl_decompress_mem_to_heap(comp_data, t->comp_size, &decomp_len, 0);
                if (decomp_data && decomp_len == t->uncomp_size) {
                    fwrite(decomp_data, 1, decomp_len, out);
                    ok = true;
                }
                mz_free(decomp_data);
            }

            fclose(out);
            free(chunk);

            if (ok) {
                downloaded_bytes += t->comp_size;
                updated_files++;
                printf("OK\n");
            }
            else {
                remove(t->rel_path);
                printf("DECOMPRESS ERROR (method %u)!\n", t->method);
            }
        }

        if (pipe) PCLOSE(pipe);
        remove("ggau_dl.cfg");
    }

    free(tasks);
    free(cd_alloc);
    free(tail_data);

    printf("\nDone! Updated files: %u | Downloaded: %.2f MB instead of %.2f MB.\n",
        updated_files, downloaded_bytes / (1024.0 * 1024.0), total_size / (1024.0 * 1024.0));

    return 0;
}

int main(void) {
   
    int code = run_patcher();
#ifdef _WIN32
    printf("\nPress any key to exit...");
    _getch();
#endif
    return code;
}