Name: dnocam-viewer
Version: 1.7.14
Release: 2
Summary: DNO.CAM Viewer - live IP cameras and recording
License: Proprietary and LGPLv2+ and MIT
Group: Video
Packager: DNO-iT
URL: https://dno-it.ru
Source0: dnocam-viewer-1.7.14.tar.gz
Source1: dnocam-go2rtc-linux-amd64
Source2: dnocam-embedded-ffmpeg6-rosa2021.1.tar.gz
ExclusiveArch: x86_64
%global debug_package %{nil}
%global _debugsource_packages 0
# Private FFmpeg6/Intel dispatcher DSOs, not global system providers.
%global __requires_exclude ^lib(avcodec|avformat|avutil|swscale|swresample|mfx)\\.so
%global __provides_exclude_from ^/usr/lib64/dnocam-viewer/ffmpeg/.*$

BuildRequires: cmake >= 3.18
BuildRequires: gcc-c++
BuildRequires: make
BuildRequires: pkgconfig(Qt5Widgets)
BuildRequires: pkgconfig(Qt5Network)
BuildRequires: pkgconfig(Qt5Multimedia)
BuildRequires: pkgconfig(libavformat)
BuildRequires: pkgconfig(libavcodec)
BuildRequires: pkgconfig(libavutil)
BuildRequires: pkgconfig(libswscale)
BuildRequires: pkgconfig(libswresample)
%description
DNO.CAM Viewer with private restricted FFmpeg6 shared libraries and Intel
Media SDK dispatcher. Native H264/HEVC/AAC codecs and hardware vendor
implementations are not bundled. An independent external runtime can override
all five FFmpeg libraries together.
%package recorder
Summary: DNO.CAM Recorder - background recording server
Requires: %{name} = %{version}-%{release}
Recommends: smartmontools
Requires(post): systemd
Requires(preun): systemd
Requires(postun): systemd
%description recorder
DNO.CAM Recorder with RTSP packet recording and optional hardware decoding.
%prep
%setup -q
%build
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_SKIP_RPATH=ON -DFFMPEG_BUNDLE_DIR= -DCMAKE_INSTALL_PREFIX=/usr
cmake --build build -- %{?_smp_mflags}
%install
install -Dm755 build/dnocam-viewer %{buildroot}/usr/libexec/dnocam-viewer/dnocam-viewer
install -Dm755 build/dnocam-recorder %{buildroot}/usr/libexec/dnocam-viewer/dnocam-recorder
install -Dm755 %{SOURCE1} %{buildroot}/usr/libexec/dnocam-viewer/go2rtc
install -d %{buildroot}/usr/lib64/dnocam-viewer/ffmpeg
tar --no-same-owner -xzf %{SOURCE2} -C %{buildroot}/usr/lib64/dnocam-viewer/ffmpeg
install -Dm755 packaging/codec-runtime-launch.sh %{buildroot}/usr/bin/dnocam-viewer
install -Dm755 packaging/codec-runtime-launch.sh %{buildroot}/usr/bin/dnocam-recorder
install -Dm644 packaging/dnocam-viewer.desktop %{buildroot}/usr/share/applications/dnocam-viewer.desktop
install -Dm644 resources/app_icon.png %{buildroot}/usr/share/icons/hicolor/256x256/apps/dnocam-viewer.png
install -Dm644 packaging/dnocam-recorder.service %{buildroot}/usr/lib/systemd/system/dnocam-recorder.service
%post recorder
if [ -d /run/systemd/system ]; then
 systemctl daemon-reload >/dev/null 2>&1 || :
 if [ $1 -eq 1 ]; then
  systemctl enable --now dnocam-recorder.service >/dev/null 2>&1 || :
 else
  systemctl try-restart dnocam-recorder.service >/dev/null 2>&1 || :
 fi
fi
%preun recorder
if [ $1 -eq 0 ] && [ -d /run/systemd/system ]; then
 systemctl disable --now dnocam-recorder.service >/dev/null 2>&1 || :
fi
%postun recorder
if [ -d /run/systemd/system ]; then systemctl daemon-reload >/dev/null 2>&1 || :; fi
%files
/usr/libexec/dnocam-viewer/dnocam-viewer
/usr/libexec/dnocam-viewer/go2rtc
/usr/lib64/dnocam-viewer/
/usr/bin/dnocam-viewer
/usr/share/applications/dnocam-viewer.desktop
/usr/share/icons/hicolor/256x256/apps/dnocam-viewer.png
%license packaging/licenses/*.txt
%doc packaging/ROSA-CODECS.txt
%files recorder
/usr/libexec/dnocam-viewer/dnocam-recorder
/usr/bin/dnocam-recorder
/usr/lib/systemd/system/dnocam-recorder.service
