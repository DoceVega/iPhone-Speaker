# PhoneSpeaker

iPhone as a low-latency Wi-Fi speaker for a Windows PC.

1. Actions tab → latest "Build" run → download both artifacts.
2. Install the IPA with SideStore or Sideloadly.
3. Run `PhoneSpeaker.exe` on the PC. Allow it through the firewall on private networks.
4. Type the PC's IP address into the app and press Start. Allow local network access.

Keep the headset plugged in: Windows needs an output device to capture from.

Sender options for A/B tests: `--no-low-period`, `--no-qos`, `--no-redundancy`.

Layout: `core/` shared protocol and jitter buffer (C), `pc/` Windows sender, `ios/` app, `tests/`.
