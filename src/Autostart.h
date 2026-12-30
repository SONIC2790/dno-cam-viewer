#pragma once
#include <QString>

// Запуск программы при входе пользователя в систему (свёрнутой в трей, ключ --tray).
// Windows: HKCU\Software\Microsoft\Windows\CurrentVersion\Run, значение «DNO.CAM Viewer».
// Linux: ~/.config/autostart/dnocam-viewer.desktop.
namespace Autostart {
inline const char *kTrayArg = "--tray";
bool enabled();
bool setEnabled(bool on); // false — не удалось записать
}
