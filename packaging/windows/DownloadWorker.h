// Изолированный процесс одной выгрузки. Параметры приходят из просмотрщика по анонимному каналу.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wincrypt.h>
typedef struct { DWORD year, month, day, hour, minute, second; } DeviceTime;
static BOOL readField(char *value, DWORD capacity)
{
    static char line[4096];
    DWORD read, used = 0;
    for (;;) {
        char ch;
        if (!ReadFile(GetStdHandle(STD_INPUT_HANDLE), &ch, 1, &read, NULL) || !read) return FALSE;
        if (ch == '\n') break;
        if (used >= sizeof(line)-1) return FALSE;
        if (ch != '\r') line[used++] = ch;
    }
    line[used] = 0;
    DWORD size = capacity - 1;
    if (!line[0]) size = 0;
    else if (!CryptStringToBinaryA(line, 0, CRYPT_STRING_BASE64, (BYTE *)value, &size, NULL, NULL))
        return FALSE;
    SecureZeroMemory(line, sizeof(line));
    value[size] = 0;
    return lstrlenA(value) == (int)size;
}

#define READ(field) readField(field, sizeof(field))

static DWORD numberOf(const char *s, int length)
{
    DWORD n = 0;
    for (int i = 0; i < length; ++i) {
        if (s[i] < '0' || s[i] > '9') return 0;
        n = n * 10 + (s[i] - '0');
    }
    return n;
}

static BOOL readTime(DeviceTime *time)
{
    char s[20];
    if (!READ(s) || lstrlenA(s) != 14) return FALSE;
    time->year = numberOf(s, 4);
    time->month = numberOf(s+4, 2);
    time->day = numberOf(s+6, 2);
    time->hour = numberOf(s+8, 2);
    time->minute = numberOf(s+10, 2);
    time->second = numberOf(s+12, 2);
    return time->year && time->month && time->day;
}

static void sendLine(const char *s)
{
    DWORD written;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), s, lstrlenA(s), &written, NULL);
}

static BOOL stopped(void)
{
    DWORD available;
    return !PeekNamedPipe(GetStdHandle(STD_INPUT_HANDLE), NULL, 0, NULL, &available, NULL) || available;
}

static char host[512], user[256], password[256], path[250];
static int port, channel;
static DeviceTime from, to;

static BOOL readRequest(void)
{
    static char portText[10], channelText[10], dir[1024];
    static WCHAR wide[512], shortDir[512];
    if (!READ(host) || !READ(portText) || !READ(user) || !READ(password) ||
        !READ(channelText) || !readTime(&from) || !readTime(&to) || !READ(dir)) return FALSE;
    port = numberOf(portText, lstrlenA(portText));
    channel = numberOf(channelText, lstrlenA(channelText));
    if (port <= 0 || port > 65535 || channel <= 0 ||
        !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, dir, -1, wide, 512)) return FALSE;
    DWORD len = GetShortPathNameW(wide, shortDir, 512);
    WCHAR *base = len && len < 512 ? shortDir : wide;
    BOOL lost = FALSE;
    BOOL utf8 = GetACP() == CP_UTF8;
    if (!WideCharToMultiByte(CP_ACP, utf8 ? 0 : WC_NO_BEST_FIT_CHARS, base, -1, path,
                             sizeof(path) - 16, NULL, utf8 ? NULL : &lost) || lost) return FALSE;
    lstrcatA(path, OUTPUT_NAME);
    return TRUE;
}

static int download(HMODULE lib);

static int run(void)
{
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    static char root[1024];
    static WCHAR dll[1024];
    if (!READ(root) || !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, root, -1, dll, 1000)
        || !SetCurrentDirectoryW(dll)) return 10;
    lstrcatW(dll, SDK_NAME);
    HMODULE lib = LoadLibraryExW(dll, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!lib) return 10;
    int result = download(lib);
    FreeLibrary(lib);
    return result;
}


// Точка входа без библиотек времени выполнения компилятора.
void start(void)
{
    ExitProcess(run());
}
