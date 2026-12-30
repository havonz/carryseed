<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# tvOS HTTPS probe

This small tvOS app fetches Apple's public connectivity page with an uncached
`URLSession` request and displays only the HTTP status and byte count, or the
error domain and code. It tests the tvOS app's DNS, TLS, and HTTP path without an
Apple Account or developer access to the device.

```sh
tests/devices/tv-network-probe/build.sh
carryseed install device='Apple TV Network Test' file="$PWD/build/tv-network-probe/TVNetworkProbe.ipa"
carryseed open device='Apple TV Network Test' bundle=com.carryseed.tvnetworkprobe
carryseed screen device='Apple TV Network Test' image=false text=true
```

On a new tvOS 27.3 device, this displayed `HTTPS 200, 68 bytes` both before and
after a cold restart. The Apple TV app's pre-login “Check your Internet
connection” screen is a separate result.
