<!-- SPDX-License-Identifier: BSD-2-Clause -->
# RTL8733BU source boundary

The USB binding, hashes, station policy, link rules, statistics and family
adapter are PIE code under BSD-2-Clause. No firmware bytes or RTL8733B
tuning tables are compiled into the driver. The firmware and the hardware
programs come from the separate pie-firmware-rtw8733b package. That package
is GPL-2.0 data.

Seven files keep BSD-3-Clause notices. r33_efuse.c adapts the compressed map
mechanism from Linux rtw88 v6.18. r33_cam.c adapts its security CAM layout.
Their notices name Realtek Corporation. r33_chip.c and r33_tx.c adapt
PIErtw88's power, firmware and descriptor mechanisms. r33_radio.c adapts the
conditional table streams and serial RF writes of PIErtw88/rtw88_phy.c. Its
notice names Realtek Corporation. r33_rx.c adapts the signal readings and
the receive aggregate parser of PIErtw88/rtw88_wire.c, and r33_data.c its
firmware header and descriptor checks. The notices of r33_chip.c, r33_tx.c,
r33_rx.c and r33_data.c name Realtek Corporation, Martin Blumenstingl and
Jernej Skrabec. Each file keeps a dated modification notice.
PIErtw88/upstream.json pins the BSD upstream.

The vnode reader follows PIErtw88/rtw88_xnu.c. PIE80211Family supplies
net80211, EAPOL, CCMP packet numbers, replay checks and Ethernet delivery.

Register addresses, fields, wire formats and step order are facts. They come
from the vendor driver at revision a555e01b3dc121a31cbb04444f918be650be5c71
and from register values measured on the hardware. No vendor function is
imported or compiled. The generator in pie-firmware-rtw8733b extracts the
ordered hardware data. The driver supplies bounded interpretation, factory
inputs and policy.
