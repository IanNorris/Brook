# Mission Control needs only Python 3's standard library; this shell exists
# for running it or its tests on a machine without a system python3.
{ pkgs ? import <nixpkgs> { } }:
pkgs.mkShell { packages = [ pkgs.python3 ]; }
