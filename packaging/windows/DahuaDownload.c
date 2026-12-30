// Win32 NetSDK 3.4: LLONG и LDWORD имеют размер указателя.
#define SDK_NAME L"\\dhnetsdk.dll"
#define OUTPUT_NAME "\\source.dav"
#include "DownloadWorker.h"

#define REQUIRED(type, name, args) \
    type (WINAPI *name) args = (type (WINAPI *) args)GetProcAddress(lib, "CLIENT_" #name); \
    if (!name) return 10

static volatile LONG disconnected;
static void WINAPI onDisconnect(LONG id, char *ip, int portNumber, DWORD data)
{
    disconnected = 1;
}

static int download(HMODULE lib)
{
    typedef void (WINAPI *Disconnect)(LONG, char *, int, DWORD);
    REQUIRED(BOOL, Init, (Disconnect, DWORD));
    REQUIRED(void, Cleanup, (void));
    REQUIRED(void, SetConnectTime, (int, int));
    REQUIRED(LONG, LoginEx2, (char *, int, char *, char *, int, void *, void *, int *));
    REQUIRED(BOOL, Logout, (LONG));
    REQUIRED(LONG, DownloadByTimeEx, (LONG, int, int, DeviceTime *, DeviceTime *, char *, void *, DWORD, void *, DWORD, void *));
    REQUIRED(BOOL, GetDownloadPos, (LONG, int *, int *));
    REQUIRED(BOOL, StopDownload, (LONG));
    if (!readRequest() || stopped() || !Init(onDisconnect, 0)) return 10;
    static DWORD info[256]; // Буфер NET_DEVICEINFO_Ex, поля для скачивания не нужны.
    int result = 10, error = 0;
    SetConnectTime(4000, 1);
    LONG id = LoginEx2(host, port, user, password, 0, NULL, info, &error);
    SecureZeroMemory(password, sizeof(password));
    if (!id) {
        if (error == 1 || error == 2 || error == 4 || error == 5 || error == 6) result = 11;
        goto cleanup;
    }
    sendLine("LOGIN\n");
    if (stopped()) goto logout;
    // В NetSDK каналы начинаются с нуля, тип 0 означает все виды записи.
    LONG job = DownloadByTimeEx(id, channel - 1, 0, &from, &to, path, NULL, 0, NULL, 0, NULL);
    if (!job) goto logout;
    int previous = 0, stable = 0;
    while (!stopped() && !disconnected) {
        int total = 0, done = 0;
        if (!GetDownloadPos(job, &total, &done)) break;
        if (done == -1) { result = 0; break; }
        if (done < 0) break;
        // На 3.4.8 опрос по завершении возвращает одинаковые счётчики вместо -1.
        stable = total > 0 && done >= total && previous == done ? stable + 1 : 0;
        previous = done;
        if (stable >= 4) { result = 0; break; }
        unsigned pos = total > 0 && done <= total ? (unsigned)((double)done * 100.0 / total) : 0;
        char line[9] = "POS 000\n";
        line[4] += pos / 100;
        line[5] += pos / 10 % 10;
        line[6] += pos % 10;
        sendLine(line);
        Sleep(150);
    }
    StopDownload(job);
logout:
    Logout(id);
cleanup:
    Cleanup();
    return result;
}
