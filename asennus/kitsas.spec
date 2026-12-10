# Kitsas (MCP-build) – Fedora RPM
#
# Käännös (CI tekee tämän Fedora-kontissa):
#   git archive --prefix=kitsas-$VER/ -o ~/rpmbuild/SOURCES/kitsas-$VER.tar.gz HEAD
#   rpmbuild -bb asennus/kitsas.spec --define "ver $VER" --define "rel 1"
#
# Muokattu versio Kitsaasta. Kitsas Oy ei tarjoa mitään tukea tälle muokatulle ohjelmistolle.

%{!?ver: %global ver 0.0.0}
%{!?rel: %global rel 1}

Name:           kitsas
Version:        %{ver}
Release:        %{rel}%{?dist}
Summary:        Kitsas-kirjanpito-ohjelma, jossa on MCP-palvelin tekoälyavustajia varten
License:        GPL-3.0-or-later
URL:            https://github.com/petrikosk/kitupiikki
Source0:        %{name}-%{version}.tar.gz

BuildRequires:  gcc-c++
BuildRequires:  make
BuildRequires:  qt6-qtbase-devel
BuildRequires:  qt6-qtsvg-devel
BuildRequires:  qt6-qtwebengine-devel
BuildRequires:  qt6-qtpdf-devel
BuildRequires:  qt6-qtwebchannel-devel
BuildRequires:  qt6-qtpositioning-devel
BuildRequires:  qt6-qt5compat-devel
BuildRequires:  libzip-devel
BuildRequires:  desktop-file-utils

# SQLite-ajuri ja kuvaformaatit ovat Qt-liitännäisiä, joita automaattiset
# riippuvuudet eivät tunnista
Requires:       qt6-qtbase
Requires:       qt6-qtimageformats
Requires:       qt6-qtsvg
Requires:       hicolor-icon-theme

%description
Muokattu versio Kitsas-kirjanpito-ohjelmasta (haara mcp-server), jossa on
sisäänrakennettu MCP-palvelin (Model Context Protocol) tekoälyavustajia
varten. Avustaja voi lukea kirjanpitoa ja ehdottaa muutoksia, jotka
tallennetaan vain käyttäjän vahvistuksella.

Kitsas Oy ei tarjoa mitään tukea tälle muokatulle ohjelmistolle.

%prep
%autosetup -n %{name}-%{version}

%build
mkdir -p build
cd build
%{qmake_qt6} ../kitsas/kitsas.pro "CONFIG+=release"
%make_build

%install
install -Dm0755 build/kitsas %{buildroot}%{_bindir}/kitsas
install -Dm0644 kitsas.svg %{buildroot}%{_datadir}/icons/hicolor/scalable/apps/kitsas.svg
install -Dm0644 kitsas.png %{buildroot}%{_datadir}/icons/hicolor/256x256/apps/kitsas.png
install -Dm0644 kitsas.desktop %{buildroot}%{_datadir}/applications/kitsas.desktop
desktop-file-validate %{buildroot}%{_datadir}/applications/kitsas.desktop

%files
%license LICENSE
%doc README.md kitsas/mcp/SUUNNITELMA.md
%{_bindir}/kitsas
%{_datadir}/applications/kitsas.desktop
%{_datadir}/icons/hicolor/scalable/apps/kitsas.svg
%{_datadir}/icons/hicolor/256x256/apps/kitsas.png

%changelog
* Thu Dec 10 2026 petrikosk <noreply@github.com> - %{ver}-%{rel}
- Automaattinen käännös GitHub Actionsissa
