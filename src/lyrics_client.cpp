#define _WIN32_WINNT 0x0600
#include <windows.h>
#include <winhttp.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>

#include "lyrics_client.h"

struct LyricsJob {
    int generation;
    char title[256];
    char artist[256];
    char album[256];
    LyricsReadyCb cb;
};

static std::string url_encode_utf8(const char *s) {
    static const char *hex = "0123456789ABCDEF";
    std::string out;
    if (!s) return out;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        unsigned char c = *p;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back((char)c);
        } else if (c == ' ') {
            out.append("%20");
        } else {
            out.push_back('%');
            out.push_back(hex[(c >> 4) & 0xF]);
            out.push_back(hex[c & 0xF]);
        }
    }
    return out;
}

static void append_utf8_codepoint(std::string &out, unsigned int cp) {
    if (cp <= 0x7F) {
        out.push_back((char)cp);
    } else if (cp <= 0x7FF) {
        out.push_back((char)(0xC0 | ((cp >> 6) & 0x1F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back((char)(0xE0 | ((cp >> 12) & 0x0F)));
        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    } else {
        out.push_back((char)(0xF0 | ((cp >> 18) & 0x07)));
        out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    }
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static int extract_json_string(const std::string &json, const char *key, std::string &out) {
    std::string needle = std::string("\"") + key + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return 0;
    pos += needle.size();
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == ':')) pos++;
    if (pos >= json.size() || json[pos] != '"') return 0;
    pos++;

    out.clear();
    while (pos < json.size()) {
        char c = json[pos++];
        if (c == '"') return 1;
        if (c == '\\' && pos < json.size()) {
            char e = json[pos++];
            if (e == 'n') out.push_back('\n');
            else if (e == 'r') { /* ignore */ }
            else if (e == 't') out.push_back('\t');
            else if (e == '"' || e == '\\' || e == '/') out.push_back(e);
            else if (e == 'u' && pos + 4 <= json.size()) {
                int h0 = hex_val(json[pos]), h1 = hex_val(json[pos + 1]),
                    h2 = hex_val(json[pos + 2]), h3 = hex_val(json[pos + 3]);
                if (h0 >= 0 && h1 >= 0 && h2 >= 0 && h3 >= 0) {
                    unsigned int cp = (unsigned int)((h0 << 12) | (h1 << 8) | (h2 << 4) | h3);
                    pos += 4;
                    if (cp >= 0xD800 && cp <= 0xDBFF && pos + 6 <= json.size() &&
                        json[pos] == '\\' && json[pos + 1] == 'u') {
                        int l0 = hex_val(json[pos + 2]), l1 = hex_val(json[pos + 3]),
                            l2 = hex_val(json[pos + 4]), l3 = hex_val(json[pos + 5]);
                        if (l0 >= 0 && l1 >= 0 && l2 >= 0 && l3 >= 0) {
                            unsigned int low = (unsigned int)((l0 << 12) | (l1 << 8) | (l2 << 4) | l3);
                            if (low >= 0xDC00 && low <= 0xDFFF) {
                                cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
                                pos += 6;
                            }
                        }
                    }
                    append_utf8_codepoint(out, cp);
                }
            }
        } else {
            out.push_back(c);
        }
    }
    return 0;
}

static int http_get_lrclib(const std::string &path_utf8, std::string &body) {
    body.clear();
    int wlen = MultiByteToWideChar(CP_UTF8, 0, path_utf8.c_str(), -1, NULL, 0);
    if (wlen <= 0) return 0;
    std::wstring wpath((size_t)wlen, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, path_utf8.c_str(), -1, &wpath[0], wlen);
    if (!wpath.empty() && wpath.back() == L'\0') wpath.pop_back();

    HINTERNET hSession = WinHttpOpen(L"AirPlayWindows/1.2", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, NULL, NULL, 0);
    if (!hSession) return 0;
    WinHttpSetTimeouts(hSession, 4000, 4000, 4000, 4000);

    HINTERNET hConnect = WinHttpConnect(hSession, L"lrclib.net", INTERNET_DEFAULT_HTTPS_PORT, 0);
    HINTERNET hRequest = NULL;
    int ok = 0;

    if (hConnect) {
        hRequest = WinHttpOpenRequest(hConnect, L"GET", wpath.c_str(), NULL, WINHTTP_NO_REFERER,
                                      WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    }
    if (hRequest && WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(hRequest, NULL)) {
        DWORD status = 0;
        DWORD st_sz = sizeof(status);
        WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &st_sz, WINHTTP_NO_HEADER_INDEX);
        if (status == 200) {
            DWORD avail = 0;
            while (WinHttpQueryDataAvailable(hRequest, &avail) && avail > 0) {
                std::string chunk(avail, '\0');
                DWORD read = 0;
                if (WinHttpReadData(hRequest, &chunk[0], avail, &read) && read > 0) {
                    body.append(chunk.data(), read);
                    if (body.size() > 256 * 1024) break;
                } else {
                    break;
                }
            }
            ok = !body.empty();
        }
    }

    if (hRequest) WinHttpCloseHandle(hRequest);
    if (hConnect) WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return ok;
}

static DWORD WINAPI lyrics_worker(LPVOID param) {
    LyricsJob *job = (LyricsJob *)param;
    if (!job) return 0;

    std::string body;
    std::string path = "/api/get?artist_name=" + url_encode_utf8(job->artist) +
                       "&track_name=" + url_encode_utf8(job->title);
    if (job->album[0] != '\0') {
        path += "&album_name=" + url_encode_utf8(job->album);
    }

    int got = http_get_lrclib(path, body);
    if (!got) {
        std::string q = std::string(job->artist) + " " + std::string(job->title);
        got = http_get_lrclib("/api/search?q=" + url_encode_utf8(q.c_str()), body);
    }

    std::string text;
    int is_synced = 0;
    if (got) {
        if (extract_json_string(body, "syncedLyrics", text) && !text.empty()) {
            is_synced = 1;
        } else if (extract_json_string(body, "plainLyrics", text) && !text.empty()) {
            is_synced = 0;
        } else {
            text.clear();
        }
    }

    if (job->cb) {
        job->cb(job->generation, is_synced, text.empty() ? NULL : text.c_str());
    }
    free(job);
    return 0;
}

extern "C" void lyrics_fetch_async(int generation, const char *title, const char *artist, const char *album, LyricsReadyCb cb) {
    if (!title || title[0] == '\0' || !cb) return;
    LyricsJob *job = (LyricsJob *)calloc(1, sizeof(LyricsJob));
    if (!job) return;
    job->generation = generation;
    snprintf(job->title, sizeof(job->title), "%s", title);
    snprintf(job->artist, sizeof(job->artist), "%s", artist ? artist : "");
    snprintf(job->album, sizeof(job->album), "%s", album ? album : "");
    job->cb = cb;

    HANDLE th = CreateThread(NULL, 0, lyrics_worker, job, 0, NULL);
    if (th) CloseHandle(th);
    else free(job);
}