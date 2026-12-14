%global buildforkernels akmod
%global debug_package %{nil}

%global prjname blpoke2
%global kmodname blpoke2

Name:           %{prjname}-kmod
Version:        1.0.0
Release:        5%{?dist}
Summary:        Full-range brightness for AMD ATIF-limited panels
License:        GPL-2.0-only
URL:            https://example.invalid/%{prjname}
Source0:        %{prjname}-%{version}.tar.gz

BuildRequires:  gcc
BuildRequires:  make
BuildRequires:  kmodtool
BuildRequires:  elfutils-libelf-devel

# kmodtool generates the akmod and per-kernel kmod packages.
%{expand:%(kmodtool --target %{_target_cpu} --kmodname %{kmodname} %{?buildforkernels:--%{buildforkernels}} %{?kernels:--for-kernels "%{?kernels}"} 2>/dev/null) }

%package -n %{prjname}-kmod-common
Summary:        Common files for the blpoke2 kernel module
BuildArch:      noarch

%description -n %{prjname}-kmod-common
Common files and boot-time module loading configuration for blpoke2.

%description
The panel in some AMD laptops reports a non-zero minimum input signal in
its ATIF brightness table.  amdgpu honours that minimum, so the backlight
cannot be turned down (or off) even though the PWM hardware supports the
full range.

blpoke2 hooks the amdgpu brightness conversion helpers to map the
userspace range linearly onto the full 16-bit PWM range and reprograms
the ABM table with a zero minimum.  It uses no private amdgpu structure
offsets, only kprobe-resolved function entry points, and reapplies the
ABM setting after suspend/resume.

This package contains the akmod build of the blpoke2 kernel module.

%prep
%{?kmodtool_check}
%setup -q -c
for kernel_version in %{?kernel_versions}; do
    cp -a %{prjname}-%{version} _kmod_build_${kernel_version%%___*}
done

%build
for kernel_version in %{?kernel_versions}; do
    make %{?_smp_mflags} -C ${kernel_version##*___} M=${PWD}/_kmod_build_${kernel_version%%___*} modules
done

%install
for kernel_version in %{?kernel_versions}; do
    install -D -m 755 _kmod_build_${kernel_version%%___*}/blpoke2.ko \
        %{buildroot}%{kmodinstdir_prefix}/${kernel_version%%___*}/%{kmodinstdir_postfix}/blpoke2.ko
done
mkdir -p %{buildroot}%{_prefix}/lib/modules-load.d
echo blpoke2 > %{buildroot}%{_prefix}/lib/modules-load.d/blpoke2.conf
%{?akmod_install}

%files -n %{prjname}-kmod-common
%doc %{prjname}-%{version}/README.md
%{_prefix}/lib/modules-load.d/blpoke2.conf

%changelog
* Mon Dec 14 2026 Tom B <tb@localhost> - 1.0.0-1
- Initial akmod packaging
