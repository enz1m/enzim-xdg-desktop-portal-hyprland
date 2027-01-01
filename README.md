> This is the enzimOS fork. Questions about it are welcome on the [enzimOS forum](https://forum.enzim.dev).

# xdg-desktop-portal-hyprland

An [XDG Desktop Portal](https://github.com/flatpak/xdg-desktop-portal) backend
for Hyprland.

## Installing

First, make sure to install the required dependencies:

```
gbm
hyprland-protocols
hyprlang
hyprutils
hyprwayland-scanner
libdrm
libpipewire-0.3
libspa-0.2
sdbus-cpp
wayland-client
wayland-protocols
```

Then run the build and install command:

```sh
git clone --recursive https://github.com/hyprwm/xdg-desktop-portal-hyprland
cd xdg-desktop-portal-hyprland/
cmake -DCMAKE_INSTALL_LIBEXECDIR=/usr/lib -DCMAKE_INSTALL_PREFIX=/usr -B build
cmake --build build
sudo cmake --install build
```

## Nix

> [!CAUTION]
> XDPH should not be used from this flake directly!
> 
> Instead, use it from the [Hyprland flake](https://github.com/hyprwm/Hyprland).

There are two reasons for the above:

1. Hyprland depends on XDPH, but XDPH also depends on Hyprland. This results in
   a cyclic dependency, which is a nightmare. To counter this, we use the
   Nixpkgs Hyprland package in this flake, so that it can be later consumed by
   the Hyprland flake while overriding the Hyprland package.
2. Even if you manually do all the overriding, you may still get it wrong and
   lose out on the Cachix cache (which has XDPH as exposed by the Hyprland
   flake).

## Running, FAQs, etc.

See
[the Hyprland wiki](https://wiki.hyprland.org/Hypr-Ecosystem/xdg-desktop-portal-hyprland/)

### Optional window activation at ScreenCast start

A recorder can prefix the standard Start request's unique `handle_token` with
`enzim_focus_once_`. The desktop frontend preserves the token in the request
path and drops unknown Start options. No additional call is needed.

For a window stream, the Start response then includes `enzim_focused` (boolean).
True means the selected toplevel was active after the compositor round trip.
A missing or false value gives no focus assurance. A refusal leaves the stream
running. The offer is consumed on Start, expires five seconds after picking,
and is never restored from a token. The recorder cannot name another window,
list windows, or request focus again on the running stream.

Screens, regions, and requests without the prefix use the ordinary response.
