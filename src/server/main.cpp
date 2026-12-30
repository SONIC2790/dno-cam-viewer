// DNO.CAM Recorder — служба записи (сервер видеозаписи) DNO.CAM Viewer.
//
// Windows: служба «DnoCamRecorder» (учётная запись LocalSystem, запуск автоматически, перезапуск при сбое).
//   dnocam-recorder.exe --install     установить и запустить службу (нужны права администратора)
//   dnocam-recorder.exe --uninstall   остановить и удалить службу
//   dnocam-recorder.exe --stop | --start
//   dnocam-recorder.exe --console     запустить в окне консоли (отладка; служба при этом должна быть остановлена)
// Linux: systemd-служба dnocam-recorder.service запускает «dnocam-recorder» (без аргументов, на переднем плане).
// Папка данных: Windows — %ProgramData%\DNO.CAM Viewer\Recorder, Linux — /var/lib/dnocam-recorder
// (переменная DNOCAM_RECORDER_DIR — своя папка, для отладки).
#include "ServerConfig.h"
#include "ServerCore.h"

extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/log.h>
}

#include <QCoreApplication>
#include <QDir>
#include <QTimer>

#include <cstdio>
#include <functional>

#ifdef Q_OS_WIN
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
// В заголовках MinGW 8.1 нет части констант Vista+
#ifndef SERVICE_ACCEPT_PRESHUTDOWN
#define SERVICE_ACCEPT_PRESHUTDOWN 0x00000100
#endif
#ifndef SERVICE_CONTROL_PRESHUTDOWN
#define SERVICE_CONTROL_PRESHUTDOWN 0x0000000F
#endif
#ifndef SERVICE_CONFIG_PRESHUTDOWN_INFO
#define SERVICE_CONFIG_PRESHUTDOWN_INFO 7
typedef struct _SERVICE_PRESHUTDOWN_INFO {
    DWORD dwPreshutdownTimeout;
} SERVICE_PRESHUTDOWN_INFO;
#endif
#else
#include <csignal>
#include <unistd.h>
#endif

namespace {

int runCore(int argc, char **argv, bool console, std::function<void()> started = nullptr)
{
    QCoreApplication app(argc, argv);
    app.setApplicationName("DNO.CAM Recorder");
    app.setOrganizationName("DNO-iT");
    const QString dir = recorderDataDir();
    QDir().mkpath(dir);
    // Ключ шифрования паролей камер — в папке данных службы (Crypto::localKey берёт configDir())
    qputenv("CAMVIEWER_CONFIG_DIR", QDir::toNativeSeparators(dir).toLocal8Bit());
    RecLog::init(dir, console);
    av_log_set_level(AV_LOG_ERROR);
#if LIBAVFORMAT_VERSION_MAJOR < 58
    av_register_all();
#endif
    avformat_network_init();

    ServerCore core(dir);
    QString err;
    if (!core.start(&err)) {
        RecLog::write("Не удалось запустить службу: " + err);
        return 2;
    }
    if (started)
        started();
    QObject::connect(&app, &QCoreApplication::aboutToQuit, &core, [&core] { core.shutdown(); });
    return app.exec();
}

#ifdef Q_OS_WIN
const wchar_t kServiceName[] = L"DnoCamRecorder";
const wchar_t kDisplayName[] = L"DNO.CAM Recorder";
const wchar_t kDescription[] = L"Сервер записи DNO.CAM Viewer: запись камер по расписанию и по движению, диски записи.";

SERVICE_STATUS_HANDLE g_status = nullptr;
SERVICE_STATUS g_ss{};
int g_argc = 0;
char **g_argv = nullptr;

void report(DWORD state, DWORD waitHint = 0, DWORD exitCode = NO_ERROR)
{
    static DWORD check = 1;
    g_ss.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_ss.dwCurrentState = state;
    g_ss.dwWin32ExitCode = exitCode;
    g_ss.dwWaitHint = waitHint;
    g_ss.dwControlsAccepted = state == SERVICE_START_PENDING ? 0 : SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_PRESHUTDOWN;
    g_ss.dwCheckPoint = (state == SERVICE_RUNNING || state == SERVICE_STOPPED) ? 0 : check++;
    SetServiceStatus(g_status, &g_ss);
}

DWORD WINAPI handler(DWORD control, DWORD, LPVOID, LPVOID)
{
    switch (control) {
    case SERVICE_CONTROL_STOP:
    case SERVICE_CONTROL_PRESHUTDOWN:
    case SERVICE_CONTROL_SHUTDOWN:
        report(SERVICE_STOP_PENDING, 30000);
        if (QCoreApplication::instance())
            QMetaObject::invokeMethod(QCoreApplication::instance(), "quit", Qt::QueuedConnection);
        return NO_ERROR;
    case SERVICE_CONTROL_INTERROGATE:
        return NO_ERROR;
    default:
        return ERROR_CALL_NOT_IMPLEMENTED;
    }
}

void WINAPI serviceMain(DWORD, LPWSTR *)
{
    g_status = RegisterServiceCtrlHandlerExW(kServiceName, handler, nullptr);
    if (!g_status)
        return;
    report(SERVICE_START_PENDING, 10000);
    const int rc = runCore(g_argc, g_argv, false, [] { report(SERVICE_RUNNING); });
    report(SERVICE_STOPPED, 0, rc == 0 ? NO_ERROR : ERROR_SERVICE_SPECIFIC_ERROR);
}

QString lastError()
{
    wchar_t *buf = nullptr;
    const DWORD e = GetLastError();
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, e, 0,
                   reinterpret_cast<LPWSTR>(&buf), 0, nullptr);
    const QString s = buf ? QString::fromWCharArray(buf).trimmed() : QString::number(e);
    LocalFree(buf);
    return QString("%1 (%2)").arg(s).arg(e);
}

void out(const QString &s)
{
    std::fputs(s.toLocal8Bit().constData(), stdout);
    std::fputc('\n', stdout);
}

// Папка данных: доступ только у SYSTEM и администраторов (в ней ключ и зашифрованные пароли камер)
void secureDataDir(const QString &dir)
{
    QDir().mkpath(dir);
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)", SDDL_REVISION_1, &sd,
                                                              nullptr))
        return;
    BOOL present = FALSE, defaulted = FALSE;
    PACL dacl = nullptr;
    if (GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted) && present) {
        std::wstring p = QDir::toNativeSeparators(dir).toStdWString();
        SetNamedSecurityInfoW(&p[0], SE_FILE_OBJECT, DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
                              nullptr, nullptr, dacl, nullptr);
    }
    LocalFree(sd);
}

bool waitState(SC_HANDLE svc, DWORD want, int timeoutMs)
{
    SERVICE_STATUS s{};
    for (int t = 0; t < timeoutMs; t += 250) {
        if (!QueryServiceStatus(svc, &s))
            return false;
        if (s.dwCurrentState == want)
            return true;
        Sleep(250);
    }
    return false;
}

int controlService(bool start)
{
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    SC_HANDLE svc = scm ? OpenServiceW(scm, kServiceName, SERVICE_START | SERVICE_STOP | SERVICE_QUERY_STATUS) : nullptr;
    if (!svc) {
        out("Служба не найдена или нет прав: " + lastError());
        if (scm)
            CloseServiceHandle(scm);
        return 1;
    }
    bool ok;
    if (start) {
        ok = StartServiceW(svc, 0, nullptr) || GetLastError() == ERROR_SERVICE_ALREADY_RUNNING;
        ok = ok && waitState(svc, SERVICE_RUNNING, 20000);
    } else {
        SERVICE_STATUS s{};
        ControlService(svc, SERVICE_CONTROL_STOP, &s);
        ok = waitState(svc, SERVICE_STOPPED, 40000);
    }
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    out(ok ? "Готово" : "Не удалось: " + lastError());
    return ok ? 0 : 1;
}

int install()
{
    wchar_t exe[MAX_PATH * 2];
    GetModuleFileNameW(nullptr, exe, MAX_PATH * 2);
    const std::wstring cmd = L"\"" + std::wstring(exe) + L"\"";
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CREATE_SERVICE | SC_MANAGER_CONNECT);
    if (!scm) {
        out("Нужны права администратора: " + lastError());
        return 1;
    }
    SC_HANDLE svc = OpenServiceW(scm, kServiceName, SERVICE_ALL_ACCESS);
    if (svc) { // уже есть — обновить путь (переустановка в другую папку)
        ChangeServiceConfigW(svc, SERVICE_NO_CHANGE, SERVICE_AUTO_START, SERVICE_NO_CHANGE, cmd.c_str(), nullptr, nullptr,
                             nullptr, nullptr, nullptr, kDisplayName);
    } else {
        svc = CreateServiceW(scm, kServiceName, kDisplayName, SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS,
                             SERVICE_AUTO_START, SERVICE_ERROR_NORMAL, cmd.c_str(), nullptr, nullptr, L"Tcpip\0\0", nullptr,
                             nullptr);
    }
    if (!svc) {
        out("Не удалось создать службу: " + lastError());
        CloseServiceHandle(scm);
        return 1;
    }
    SERVICE_DESCRIPTIONW desc{const_cast<LPWSTR>(kDescription)};
    ChangeServiceConfig2W(svc, SERVICE_CONFIG_DESCRIPTION, &desc);
    // Сбой — перезапуск через 10 с, 30 с, затем через минуту; счётчик сбрасывается через сутки
    SC_ACTION actions[3] = {{SC_ACTION_RESTART, 10000}, {SC_ACTION_RESTART, 30000}, {SC_ACTION_RESTART, 60000}};
    SERVICE_FAILURE_ACTIONSW fa{};
    fa.dwResetPeriod = 86400;
    fa.cActions = 3;
    fa.lpsaActions = actions;
    ChangeServiceConfig2W(svc, SERVICE_CONFIG_FAILURE_ACTIONS, &fa);
    SERVICE_PRESHUTDOWN_INFO pre{30000}; // при выключении ПК — 30 с на то, чтобы дописать файлы
    ChangeServiceConfig2W(svc, SERVICE_CONFIG_PRESHUTDOWN_INFO, &pre);
    secureDataDir(recorderDataDir());
    const bool started = StartServiceW(svc, 0, nullptr) || GetLastError() == ERROR_SERVICE_ALREADY_RUNNING;
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    out(started ? "Служба DNO.CAM Recorder установлена и запущена" : "Служба установлена, но не запустилась: " + lastError());
    return started ? 0 : 1;
}

int uninstall()
{
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) {
        out("Нужны права администратора: " + lastError());
        return 1;
    }
    SC_HANDLE svc = OpenServiceW(scm, kServiceName, SERVICE_STOP | SERVICE_QUERY_STATUS | DELETE);
    if (!svc) {
        CloseServiceHandle(scm);
        out("Служба не установлена");
        return 0;
    }
    SERVICE_STATUS s{};
    ControlService(svc, SERVICE_CONTROL_STOP, &s);
    waitState(svc, SERVICE_STOPPED, 40000);
    const bool ok = DeleteService(svc);
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    out(ok ? "Служба удалена" : "Не удалось удалить службу: " + lastError());
    return ok ? 0 : 1;
}

BOOL WINAPI consoleCtrl(DWORD)
{
    if (QCoreApplication::instance())
        QMetaObject::invokeMethod(QCoreApplication::instance(), "quit", Qt::QueuedConnection);
    return TRUE;
}
#else
// SIGTERM / SIGINT: обработчик только ставит флаг (в нём нельзя трогать Qt), таймер в главном потоке его видит
volatile std::sig_atomic_t g_stopRequested = 0;
void onSignal(int) { g_stopRequested = 1; }
#endif

} // namespace

int main(int argc, char **argv)
{
#ifdef Q_OS_WIN
    SetConsoleOutputCP(CP_UTF8);
    const QString arg = argc > 1 ? QString::fromLocal8Bit(argv[1]) : QString();
    if (arg == "--install")
        return install();
    if (arg == "--uninstall")
        return uninstall();
    if (arg == "--start")
        return controlService(true);
    if (arg == "--stop")
        return controlService(false);
    if (arg == "--console") {
        SetConsoleCtrlHandler(consoleCtrl, TRUE);
        return runCore(argc, argv, true);
    }
    g_argc = argc;
    g_argv = argv;
    SERVICE_TABLE_ENTRYW table[] = {{const_cast<LPWSTR>(kServiceName), serviceMain}, {nullptr, nullptr}};
    if (!StartServiceCtrlDispatcherW(table)) {
        if (GetLastError() == ERROR_FAILED_SERVICE_CONTROLLER_CONNECT) {
            out("DNO.CAM Recorder — служба записи DNO.CAM Viewer.\n"
                "  --install    установить и запустить службу (от имени администратора)\n"
                "  --uninstall  удалить службу\n"
                "  --start / --stop\n"
                "  --console    запустить в этом окне (служба должна быть остановлена)");
            return 0;
        }
        return 1;
    }
    return 0;
#else
    // systemd: SIGTERM → дописать файлы и выйти
    struct sigaction sa {};
    sa.sa_handler = onSignal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    sigaction(SIGTERM, &sa, nullptr);
    sigaction(SIGINT, &sa, nullptr);
    std::signal(SIGPIPE, SIG_IGN);
    const bool console = isatty(STDERR_FILENO);
    return runCore(argc, argv, console, [] {
        auto *t = new QTimer(QCoreApplication::instance());
        QObject::connect(t, &QTimer::timeout, [] {
            if (g_stopRequested)
                QCoreApplication::quit();
        });
        t->start(200);
    });
#endif
}
