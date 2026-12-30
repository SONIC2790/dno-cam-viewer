#include "FrameSource.h"
#include "Everfocus.h"
#include "HiChip.h"
#include "Xmeye.h"

bool FrameSource::isPseudo(const QString &url)
{
    return Xmeye::isPseudo(url) || HiChip::isPseudo(url) || Everfocus::isPseudo(url);
}

bool FrameSource::isLive(const QString &url) { return Everfocus::isLivePseudo(url); }

std::unique_ptr<FrameSource> FrameSource::create(const QString &url)
{
    if (Xmeye::isPseudo(url))
        return std::make_unique<Xmeye::Playback>();
    if (HiChip::isPseudo(url))
        return std::make_unique<HiChip::Playback>();
    if (Everfocus::isLivePseudo(url))
        return std::make_unique<Everfocus::Live>();
    if (Everfocus::isPseudo(url))
        return std::make_unique<Everfocus::Playback>();
    return nullptr;
}

QString FrameSource::title(const QString &url)
{
    if (HiChip::isPseudo(url))
        return QStringLiteral("CamHi");
    if (Everfocus::isPseudo(url))
        return QStringLiteral("EverFocus");
    return QStringLiteral("XMeye");
}
