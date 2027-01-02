# piewifi

WiFi for PIE, in five kexts:

- `PIE80211Family.kext` is OpenBSD's net80211, the 802.11 stack, for a
  station. It does WPA2-PSK in the kernel.
- `PIEbwfm.kext` runs OpenBSD's bwfm driver for the CYW43455 of the
  Raspberry Pi 4 and 500, on SDIO. bwfm attaches its own 802.11 state to
  the family and drives net80211 as in OpenBSD.
- `PIErtw88.kext` drives the RTL8821CS in the RG353V internal SDIO slot.
  It uses the BSD-licensed rtw88 hardware implementation and tables with
  PIE's native SDIO and station interfaces.

- `PIErtw8733bu.kext` implements RTL8733BU USB station operation on RK3566.
  It loads external radio data and NIC firmware. It uses passive 2.4 GHz
  scans, 20 MHz, legacy TX rates and hardware pairwise and group CCMP.
- `PIEqwx.kext` runs OpenBSD's qwx driver for the QCA6390 of the Mangmi
  Air X Pro, on PCI Express. It uses the family as PIEbwfm does.

## Country

Set the country the device is used in before joining a network:

    pie-wifi country XX

XX is the country's two-letter code. No package sets one. The setting is
kept in `/var/db/wifi/country` and used again after a restart. PIErtw88 and
PIErtw8733bu use the country's channels for indoors. Some countries do not
allow all of them outdoors, often channels 36 to 48.

Without a country, PIErtw88 and PIErtw8733bu use the worldwide rules:
they join networks on 2.4 GHz channels 1 to 11 only, and on no 5 GHz
channel. PIErtw8733bu also keeps to the lowest power limit of all
countries in its data file. PIEbwfm and PIEqwx leave the chip at the default
of its firmware. `pie-wifi(8)` has the details.

## RG353V station support

PIErtw88 drives the RTL8821CS on 2.4 and 5 GHz with 20 MHz channels. It
supports open networks and WPA2-PSK with CCMP. Data uses the legacy rates
and, with an HT access point, MCS 0 to 7 with aggregation. The chip's
firmware chooses the rate. VHT, 40 and 80 MHz, AP mode, Bluetooth and
power saving are deferred.

Country settings use pinned wireless-regdb data under its ISC licence.
The power calculation intersects country limits, chipset calibration and
board limits. The initial test profile caps conducted power at 10 dBm and
reserves 6 dB for antenna gain. These are conservative bring-up settings,
not measured antenna characteristics. Board RF validation remains pending.
An unknown profile is rejected before radio initialisation. Channels with
unsupported restrictions are excluded.
An unknown country or a country with no usable channels is rejected.
On 5 GHz, the driver keeps its waiting times and its time on the channel
within the limits for stations in that data, `wmmrule ETSI`, in every
country.

When the driver has not heard the access point for 8 s, it asks it with a
probe request. Without an answer it leaves after 5 s more and scans again.

Channels with radar detection can be used as a station: 52 to 144, and
others that the country marks. The access point looks for radar, and the
driver sends only while it hears it:

- A scan only listens. The first frame of a join waits for a beacon or a
  probe answer.
- After 1 s without the access point, and after a sleep of the system,
  sending waits until it is heard. After 8 s, the driver leaves without
  asking.
- The power is at most 200 mW, or less if the country says so.

On all channels, the driver stops sending as soon as the access point
announces another channel, and scans again. If frames still wait in the
chip then, the card is reset first, which takes a few seconds. An
announcement is not protected, as management frame protection is not
supported: somebody who imitates the access point can end the link with
it.

The driver needs the RK3566 internal-slot SDIO host in kernel pie10 or
later. Matching is limited to the RTL8821CS SDIO function. The initial
power profile is experimental. Keep USB Ethernet available during trials.
The `piewifi-rtw88` package holds `PIErtw88.kext`.

## QCA6390

`PIEqwx.kext` needs a kernel with `<pie/pci.h>` and support for the SM8250,
12377.121.6+pie33 or later. It uses 32 PCI messages, which the kernel sets
up. The `piewifi-qwx` package holds it. The driver is experimental and
transmits with at most 10 dBm, or less where the country or the channel
allows less.

At the start the log has a line for each stage: the messages, the chip's
version, the firmware, the chip ready, and the first scan. The line that
is missing, or the error in its place, shows where a start ends.

When the access point sends no beacons, the driver asks it with a probe
request, and joins again if no answer comes. A handshake that takes more
than 10 s or a key that the chip refuses ends the join. When the firmware
stops, the driver starts the chip again. `pie-wifi status` shows the
recoveries and the problem. An interface down tells the access point that
the station leaves.

Roaming to another access point during a connection, WEP, management frame
protection and power saving are left out.

## Layout

- `src/openbsd-src` is a submodule at OpenBSD's release point. The build
  uses its `sys/net80211`, the AES, SHA, MD5, HMAC, CMAC and key wrap code
  of `sys/crypto`, the red-black trees of `sys/sys/tree.h` and
  `sys/kern/subr_tree.c`, bwfm: `sys/dev/ic/bwfm*` and
  `sys/dev/sdmmc/if_bwfm_sdio*`, and qwx: `sys/dev/ic/qwx*` and
  `sys/dev/pci/if_qwx_pci.c`. The tests also take its `sys/sys/queue.h`.
- `src/rtw88` holds Linux's rtw88 headers, the RTL8821C chip code and its
  tables, unmodified. They are dual-licensed, and the build uses them under
  BSD-3-Clause. `PIErtw88/upstream.json` pins them.
- `src/wireless-regdb` holds wireless-regdb's `db.txt` and its ISC licence,
  unmodified.
- `patches/` changes copies of upstream files. The submodule stays as it
  is.
- `PIE80211Family/private` gives net80211 the OpenBSD kernel's names:
  mbufs, the interface, timeouts and tasks of its own. net80211 never sees
  xnu's networking headers. `PIE80211Family/compat` holds the headers that
  net80211's quoted includes find, and `private` those that its angle
  includes find. WEP, TKIP and BIP are left out. Their entry points refuse
  keys and drop frames.
- `PIE80211Family/glue` holds the code behind those names, and the part
  that runs it on xnu: the family's thread, its lock and the gate.
- `PIE80211Family/include` is the family's interface for the driver kexts
  and the tool: its mbufs and its driver ioctls.
- `PIE80211Family/tests` runs net80211 and the family's code on the build
  machine.
- `piewifi/` holds the pie-wifi tool that stores networks and gives them
  to the kernel.
- `man/` holds pie-wifi's manual page.
- `PIErtw88/` holds the native SDIO Realtek adapter and its host tests.
- `PIErtw8733bu/` holds the USB RTL8733B station driver and its host tests.
- `regulatory/` generates and checks the country tables.
- `tests/` checks the pinned upstream sources and their licence notices.
- `PIEbwfm/` holds the driver kext's own code: the IOKit driver that
  matches the chip's SDIO function, the glue that runs bwfm on xnu, and the
  firmware list. `PIEbwfm/tests` runs bwfm on the build machine against a
  fake chip.
- `PIEqwx/` holds the same for the QCA6390 and qwx.

## Building

Initialise the submodule with `git submodule update --init --depth 1`.
Then, in a build root with pietoolchain and blueberry-pie-os-kernel-dev:

    make KERNEL_DEV=DIR

`KERNEL_DEV` is the root the kernel-dev package is unpacked in, by default
`/var/lib/pietoolchain/cross-root`. `PIE_SDK` names pietoolchain's SDK and
`O` the build directory, `build` by default. The kexts are
`O/PIE80211Family/PIE80211Family.kext`, `O/PIEbwfm/PIEbwfm.kext`,
`O/PIErtw88/PIErtw88.kext`, `O/PIErtw8733bu/PIErtw8733bu.kext` and
`O/PIEqwx/PIEqwx.kext`. PIErtw88 is checked against RK3566 and H700,
PIEqwx against the kernels with PCI, and the others against every PIE
kernel.
The tool is
`O/piewifi/pie-wifi`.

    make check KERNEL_DEV=DIR

builds the tests with the build machine's compiler and runs them. They
need a git checkout with the submodule. The source package leaves out the
tests and OpenBSD's queue.h, which only they read. The Realtek worker test
takes `<pie/sdio.h>` from `KERNEL_DEV`.

## Firmware

PIEbwfm reads the CYW43455's firmware, its CLM blob and the board's NVRAM
file in `/usr/share/firmware/brcm`, which the pie-firmware-brcm package
installs. It loads only files whose name, size and SHA-256 it knows.

When the SDIO host has to reset the card, PIEbwfm loads the firmware
again. The chip keeps its MAC address and gets the stored country again,
and an interface that was up comes back up. A load that fails, or a
country that does not go back, leaves the interface down until it is
brought up again. Scans are passive.

PIErtw88 loads `/usr/share/firmware/rtw88/rtw8821c_fw.bin` from
pie-firmware-rtw88. It checks the pinned firmware length and SHA-256.
The firmware remains unmodified.

The `piewifi-rtw8733bu` package holds `PIErtw8733bu.kext` for the
Realtek RTL8733BU USB chip on the Miyoo Flip. It requires
`pie-firmware-rtw8733b`, which supplies the radio tables and NIC firmware
under `/usr/share/firmware/rtw88/`. Use PIE80211Family 0.2.7 or later and the
matching pie-wifi command. Missing or outdated data leaves the radio off and appears
in `pie-wifi status`. Install the data package, then reload the driver.

The driver supports passive 2.4 GHz scans, 20 MHz station channels and
WPA2-PSK with hardware pairwise and group CCMP. Transmit rates are fixed
legacy rates. Country settings and factory calibration constrain channels
and transmit power. It does not support 5 GHz, HT, AP mode or power saving.
Automatic rate control, IQK and DPK remain later work.

An interface down tells the access point that the station leaves, so that a
quick up joins at once. An interface down/up after a worker fault restarts
firmware, radio and station setup before joining again. Receive queues remain armed during
ordinary channel changes.
The first start runs in the worker. A temporary error gets three retries,
after pauses of 1, 2 and 4 s. Removing the device cancels the retries.

The driver watches a joined link:

- After 8 s without any frame from the access point it sends a probe. When
  the probe gets no answer, it joins again.
- When 16 or more unicast frames get no answer for 20 s, or the access
  point acknowledges none of 16 sampled frames for 20 s, it joins again.
  Acknowledgements keep a one-way link up, including on an open network.
  Broadcasts that the access point sends as unicast are no answers.
- When the network has answered nothing since the join and 5 ARP,
  neighbour or DHCP requests went out within 15 s, it joins again, 15 s
  after the first request and at least 3 s after the fifth. It does this
  at most twice in a row. An answer, an interface down/up by the user or
  another access point starts a new count.
- When a new join after lost beacons or unanswered frames brings no answer
  either, it restarts the firmware and the radio. Further steps wait 1 min,
  then twice as long each time, up to 10 min. A link that worked after
  joining waits at most 1 min.
- It restarts the firmware and the radio when the firmware stops, when no
  frame leaves the chip's transmit queue for 12 s, and after a USB error.

The chip repeats a data frame up to 7 times and a frame of a join up to
15 times. At most 96 pages of 128 bytes wait in its transmit queue.

`pie-wifi watch` starts the interface again after a restart. `pie-wifi
status` shows the number of recoveries and the last reason. `sysctl
debug.rtw8733bu.stats` shows the counters, with firmware, queue and
temperature readings taken every 10 s.
The family sees only channels on which the country and factory plan allow
transmitting. A country with no such channels is refused. With no country
set, channels 1 to 11 use the lowest factory power limits. Channels 12 to
14 stay closed.

PIEqwx reads the QCA6390's firmware, its M3 image and the board data in
`/usr/share/firmware/ath11k/QCA6390/hw2.0`, which pie-firmware-qca6390
installs. It loads only files whose name, size and SHA-256 it knows.

## Boot-args

- `pie_wifi=0` keeps the driver from starting.

## Networks

`pie-wifi join SSID` asks for the passphrase and stores the key derived
from it in `/var/db/wifi/networks`, mode 0600. `pie-wifi import FILE` reads
`ssid=` and `passphrase=` lines, stores the networks, then deletes the
file. If the file stays, import says so and exits 3. `pie-wifi load`
gives the stored networks to the kernel.
A redirected standard input supplies the join passphrase. A terminal uses
a prompt with echo disabled. No command prints or logs a key or a passphrase.

`pie-wifi country XX` stores the regulatory country and gives it to the
kernel. `pie-wifi load` and `pie-wifi watch` give it again before the
networks. With no country stored, none is given, and the chip keeps the
default of its firmware. PIErtw88 starts with the world country `00` and
also enforces any valid programmed hardware country. A setup file holds
networks only.

Some chips have no MAC address of their own, and their driver makes up a
random one. `pie-wifi load` and `watch` store the first in `/var/db/wifi/address`
for a driver that asks for it. Only PIEqwx does, and takes it again at each
start; remove the file for a new one.
