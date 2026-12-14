# blpoke2

*Note: this thing is completely ✨vibecoded✨*

`blpoke2` is a small out-of-tree Linux kernel module that gives the built-in
AMD eDP panel a full 0..65535 backlight range.

## Why it is needed

The machine's ATIF brightness table reports:

- minimum input signal: 20 (out of 255)
- maximum input signal: 255
- a 9-point luminance curve

`amdgpu` honours the minimum, and the ABM firmware is configured with a
non-zero minimum as well.  As a result, writing 0 to
`/sys/class/backlight/amdgpu_bl1/brightness` still leaves the panel at a
clearly visible brightness.

## How it works

`blpoke2` uses kprobes, resolved by symbol name at load time, to:

1. keep `convert_brightness_to_millipercent()` linear;
2. replace `backlight_millipercent_to_pwm()` with a CIE L* perceptual
   curve, using an interpolated 257-entry LUT, to map to the full 16-bit
   PWM range;
3. make `convert_brightness_to_user()` apply the inverse curve so the
   readback matches the slider position;
4. reprogram the ABM table with `min_abm_backlight = 0`.

A PM notifier reapplies the ABM setting after suspend/resume.  No private
amdgpu structure offsets are used.  Unloading the module restores the
stock behaviour.

## Build

Manual build against the running kernel:

```sh
make
sudo insmod blpoke2.ko
# optional verbose logging:
sudo insmod blpoke2.ko debug=1
```

Build the akmod SRPM/RPM (does not install it):

```sh
mkdir -p ~/rpmbuild/{SOURCES,SPECS}
cp blpoke2-kmod.spec ~/rpmbuild/SPECS/
tar -C .. -czf ~/rpmbuild/SOURCES/blpoke2-1.0.0.tar.gz \
    --transform 's,^blpoke2,blpoke2-1.0.0,' blpoke2
rpmbuild -ba ~/rpmbuild/SPECS/blpoke2-kmod.spec
```

The resulting `akmod-blpoke2` package can be installed with `dnf`; akmods
will then build the kmod for the running and future kernels.
