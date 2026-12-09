# SpatiWorld

**SpatiWorld is a modified version of the [Firestorm](https://www.firestormviewer.org) viewer** for Second Life
and OpenSim worlds, made to be worn: with [Spatiand](https://spatiand.com) and a pair of XR glasses the world is
drawn in stereo around you, following your head, with the viewer's windows and menus as panels in front of you.
Without Spatiand it runs as an ordinary viewer in a window.

SpatiWorld is not Firestorm and is not made, endorsed or supported by the Firestorm team or by Linden Lab: do
not ask them for help with it. It is built from Firestorm's release branch `Firestorm_Release_7.2.5.81788`, as
Firestorm asks of viewers made from its code, and every change is in this repository's history on top of that
tag. Firestorm in turn is derived from Linden Lab's Second Life viewer. The source is under the GNU Lesser
General Public License 2.1 ([LICENSE](LICENSE), [doc/LICENSE-source.txt](doc/LICENSE-source.txt)); the artwork
under [doc/LICENSE-logos.txt](doc/LICENSE-logos.txt). "Second Life" and "Linden Lab" are trademarks of Linden
Research, Inc.; "Firestorm" belongs to The Phoenix Firestorm Project, Inc. Using SpatiWorld on Second Life is
subject to Linden Lab's [Policy on Third-Party Viewers](https://secondlife.com/corporate/third-party-viewers).

What is SpatiWorld's own:

- `indra/newview/spatiandstereo.cpp` -- the two eyes, the head, the panels and the pointer in the room;
- `indra/newview/spatiworldbridge.cpp` and `tools/claude-bridge/` -- a bridge through which a coding tool on your
  computer works on the scripts and notecards of your own objects, and tries animations, meshes and textures
  from files. It is off unless you switch it on (Preferences > SpatiWorld); its network door is shut unless you
  open it, and is set up only in settings ([tools/claude-bridge/README.md](tools/claude-bridge/README.md));
- the `spatiworld` skin.

## Building SpatiWorld

As Firestorm is built ([Linux](doc/building_linux.md)); the open-source configuration is `ReleaseFS_open`. The
channel is `SpatiWorld-` and what `--chan` gives:

    autobuild configure -A 64 -c ReleaseFS_open -- --chan Release --package -DOPENSIM:BOOL=ON
    autobuild build -A 64 -c ReleaseFS_open --no-configure -- --package

`--chan Release` is the published build, `SpatiWorld-Release`. A build of your own takes another name
(`--chan private-Yourname`); without `--chan` it is `SpatiWorld-private-` and the build computer's name. The
Linux package is `SpatiWorld-Release-<version>.tar.xz` in the build's `newview` folder; unpacked, `./spatiworld`
runs it in place and `./install.sh` installs it.

What follows is Firestorm's own README.

---

<img align="left" width="100" height="100" src="doc/firestorm_256.png" alt="Logo of Firestorm viewer"/>

**[Firestorm](https://www.firestormviewer.org) is a free client for 3D virtual worlds such as Second Life and various OpenSim worlds where users can create, connect and chat with others from around the world.**

This repository contains the official source code for the Firestorm viewer.

## Open Source

Firestorm is a third party viewer derived from the official [Second Life](https://github.com/secondlife/viewer) client. The client codebase has been open source since 2007 and is available under the LGPL license.

## Download

Pre-built versions of the viewer releases for Windows, Mac and Linux can be downloaded from the [official website](https://www.firestormviewer.org/choose-your-platform/).

## Build Instructions

Build instructions for each operating system can be found using the links below and in the official [wiki](https://wiki.firestormviewer.org).

- [Windows](doc/building_windows.md)
- [Mac](doc/building_macos.md)
- [Linux](doc/building_linux.md)

> [!NOTE]
> We do not provide support for compiling the viewer or issues resulting from using a self-compiled viewer. However, there is a self-compilers group within Second Life that can be joined to ask questions related to compiling the viewer: [Firestorm Self Compilers](https://tinyurl.com/firestorm-self-compilers)

## Contribute

Help make Firestorm better! You can get involved with improvements by filing bugs and suggesting enhancements via [JIRA](https://jira.firestormviewer.org) or [creating pull requests](CONTRIBUTING.md).

## Community respect

This section is guided by the [TPV Policy](https://secondlife.com/corporate/third-party-viewers) and the [Second Life Code of Conduct](https://github.com/secondlife/viewer?tab=coc-ov-file).

Firestorm code is made available during ongoing development, with the **master** branch representing the current nightly build. Developers and self-compilers are encouraged to work on their own forks and contribute back via pull requests, as detailed in the [contributing guide](CONTRIBUTING.md).

If you intend to use our code for your own viewer beyond personal use, please only use code from official release branches (for example, `Firestorm_7.1.13`), rather than from pre-release/preview or nightly builds.
