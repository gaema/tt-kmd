# Libre Computer's build of tt-kmd as DKMS source (Fedora and openSUSE). The release tool defines lc_version,
# lc_release and dkms_ver (the DKMS module version: the Debian form of the release version, so every format's
# /usr/src directory and modinfo identity name the same build).

Name:           libre-computer-tenstorrent-dkms
Version:        %{lc_version}
Release:        %{lc_release}%{?dist}
Summary:        Tenstorrent AI accelerator kernel driver (DKMS source)
License:        GPL-2.0-only
URL:            https://github.com/tenstorrent/tt-kmd
Source0:        tt-kmd.tar.gz
BuildArch:      noarch
Requires:       dkms
Provides:       tenstorrent-dkms = %{version}-%{release}
Conflicts:      tenstorrent-dkms

%description
Libre Computer's build of tt-kmd, the kernel driver for Tenstorrent Wormhole and Blackhole cards, as DKMS source:
the module is built for each installed kernel that has its headers. Also installs the udev rule that gives the
device nodes their permissions and by-id links. It stands in for Tenstorrent's own tenstorrent-dkms package.

%prep
%setup -q -n tt-kmd

%build

%install
bash contrib/packaging/stage-dkms.sh %{dkms_ver} %{buildroot}

%post
dkms add -m tenstorrent -v %{dkms_ver} --rpm_safe_upgrade >/dev/null 2>&1 || :
dkms install -m tenstorrent -v %{dkms_ver} >/dev/null 2>&1 || :
udevadm control --reload >/dev/null 2>&1 || :

%preun
dkms remove -m tenstorrent -v %{dkms_ver} --all --rpm_safe_upgrade >/dev/null 2>&1 || :

%files
%license LICENSE
/usr/src/tenstorrent-%{dkms_ver}/
/usr/lib/udev/rules.d/50-tenstorrent.rules
/usr/lib/modprobe.d/tenstorrent.conf
