# Makes a package for Fedora, openSUSE, and other systems with `rpm`;
# `make rpm` runs rpmbuild with it.
%global debug_package %{nil}
%{!?axon_version: %global axon_version 0.0.0}

Name:           axon
Version:        %{axon_version}
Release:        1%{?dist}
Summary:        AXON programming language
License:        MIT
URL:            https://m5rcel.neocities.org/axon
Recommends:     openssl-libs

%description
The interpreter for AXON, a language with static types that reads like Python,
with its standard library, type checker, formatter, linter, build tool, package
manager, and language server. OpenSSL is only needed for encrypted connections.

%install
make install BUILD=%{axon_build} DESTDIR=%{buildroot} PREFIX=/usr

%files
/usr/bin/a*
/usr/share/axon
