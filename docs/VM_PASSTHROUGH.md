# Treibertest in einer macOS-VM mit durchgereichter Arc 130V

Ziel: macOS Tahoe läuft als Gast auf dem Lunar-Lake-Laptop, die Arc 130V
(`8086:64A0`) wird per VFIO komplett an den Gast durchgereicht, und
LunarBridge wird dort geladen und mit `collect_macos.py` geprüft. Hängt die GPU,
endet nur die VM, nicht der Rechner.

**Stand:** Dieser Weg ist geplant, aber noch auf keinem Gerät ausprobiert.
Ob QEMU eine Xe2-iGPU sauber an einen macOS-Gast übergibt, klärt erst der
erste Lauf. Die Punkte unter „Offene Risiken“ sind die wahrscheinlichsten
Stolperstellen.

## Welcher Emulator

**QEMU mit KVM unter Linux.** Nur damit lassen sich eine Intel-iGPU per VFIO
durchreichen und macOS über OpenCore als Gast starten.

- VirtualBox, VMware Workstation, Hyper-V, Parallels: keine durchgereichte
  iGPU für einen macOS-Gast.
- UTM: läuft nur auf macOS als Host.
- Proxmox VE ist ebenfalls QEMU/KVM und ginge, ist auf einem Laptop aber
  unnötig schwer. Ein normales Linux mit QEMU reicht.

Empfohlen: Fedora 42 oder Ubuntu 25.04 (Kernel ab 6.12 für Lunar Lake),
QEMU ab 8.2. Für macOS-Installer, OpenCore-Image und OVMF-Firmware dient das
Projekt [OSX-KVM](https://github.com/kholia/OSX-KVM).

## Ablauf in Kürze

1. Linux auf einen USB-Stick oder eine zweite SSD installieren, VT-d an.
2. GPU beim Booten an `vfio-pci` binden.
3. OSX-KVM holen, macOS Tahoe installieren.
4. Im Gast Treiber bauen und per Installer in die OpenCore-EFI der VM legen.
5. GuC-Firmware in den Gast kopieren, `collect_macos.py` ausführen.

Der Laptop hat nur diese eine GPU. Sobald sie an `vfio-pci` hängt, zeigt der
Linux-Host kein Bild mehr. Er wird dann per SSH von einem zweiten Rechner
bedient, den macOS-Bildschirm zeigt ein VNC-Client über einen SSH-Tunnel.

## 0. Laptop mit Windows

Unter Windows selbst geht der Test nicht: Weder WSL2 noch Hyper-V geben die
integrierte GPU an eine VM ab. Windows bleibt aber unangetastet, wenn Linux
auf einer **externen USB-C-SSD** (ab 256 GB) läuft:

1. **BitLocker-Wiederherstellungsschlüssel bereitlegen** (Microsoft-Konto,
   „Geräteverschlüsselung“). Änderungen an BIOS-Einstellungen oder an der
   Bootreihenfolge können beim nächsten Windows-Start danach fragen.
2. Fedora 42 Workstation auf einen USB-Stick schreiben (Fedora Media Writer).
3. Externe SSD anschließen, vom Stick booten (Samsung: beim Start F10 für das
   Bootmenü, F2 für das BIOS), „Install to Hard Drive“ wählen und als Ziel
   **nur die externe SSD** markieren. Die interne Windows-SSD nicht anwählen.
4. Künftig über das Bootmenü von der externen SSD starten; ohne sie startet
   wie bisher Windows.

Secure Boot darf an bleiben, Fedora ist signiert. VT-d ist auf Geräten mit
Windows 11 meist schon an. Ein zweiter Rechner im selben Netz für SSH und VNC
ist nötig, weil der Laptop während des Tests kein eigenes Bild zeigt.

Auf derselben SSD hat auch ein natives macOS Platz, wie es die README als
Endziel beschreibt. Die VM ist der sicherere erste Schritt.

## 1. Host vorbereiten

BIOS: **VT-d** (Intel Virtualization Technology for Directed I/O) und
**VT-x** einschalten. Secure Boot darf an bleiben.

Pakete (Fedora):

```bash
sudo dnf install qemu-kvm qemu-img git python3 openssh-server
```

Pakete (Ubuntu):

```bash
sudo apt install qemu-system-x86 qemu-utils git python3 openssh-server
```

SSH-Server einschalten und testen, ob du dich vom zweiten Rechner anmelden
kannst, **bevor** die GPU umgebunden wird.

Kernelparameter (Fedora):

```bash
sudo grubby --update-kernel=ALL --args="intel_iommu=on iommu=pt vfio-pci.ids=8086:64a0 modprobe.blacklist=xe,i915 initcall_blacklist=sysfb_init"
```

Bei Ubuntu dieselben Parameter in `/etc/default/grub` an
`GRUB_CMDLINE_LINUX_DEFAULT` anhängen, dann:

```bash
sudo update-grub
```

Bedeutung:
- `intel_iommu=on iommu=pt`: IOMMU an, für den Host selbst durchlässig.
- `vfio-pci.ids=8086:64a0`: `vfio-pci` übernimmt die GPU beim Booten.
- `modprobe.blacklist=xe,i915`: kein Linux-Grafiktreiber fasst die GPU an,
  GuC und GT bleiben im Zustand nach der Firmware.
- `initcall_blacklist=sysfb_init`: das UEFI-Framebuffer-Gerät belegt keinen
  BAR der GPU.

Nach dem Neustart, per SSH:

```bash
tools/vm/lunarbridge-vm.sh check
```

Der Check zeigt Gerät, Samsung-Subsystem `144d:c1dd`, IOMMU-Gruppe, Treiber
(`vfio-pci`), KVM, QEMU-Version und die P-Kerne, auf denen die VM laufen
wird. Die GPU sollte allein in ihrer IOMMU-Gruppe stehen.

Ohne Kernelparameter geht es auch zur Laufzeit; dann hat xe die GPU vorher
benutzt, und das Umbinden kann scheitern:

```bash
sudo tools/vm/lunarbridge-vm.sh bind
```

Zurück an Linux:

```bash
sudo tools/vm/lunarbridge-vm.sh unbind
```

### Optional: Referenz von Linux xe

Einmal ohne die Kernelparameter `vfio-pci.ids` und `modprobe.blacklist`
booten, sodass xe die GPU übernimmt. Dann liest das Skript nur reine
debugfs-Dumps (PAT, MOCS, Workarounds, Default-LRCs, GuC-Info), dmesg und
lspci, und packt sie in ein Archiv:

```bash
sudo tools/linux/collect_xe_reference.sh
```

Der Vergleich prüft die PAT-Tabelle und die Registerreihenfolge der
RCS/CCS-Kontextbilder gegen die Portierung und listet die Golden-Werte, die
xe aus der Hardware gespeichert hat:

```bash
python3 tools/compare_xe_reference.py xe-reference-DATUM
```

Das Archiv bitte zusammen mit dem Testbericht aus dem Gast schicken.

## 2. macOS-Gast installieren

```bash
git clone --depth 1 https://github.com/kholia/OSX-KVM.git ~/OSX-KVM
```

```bash
cd ~/OSX-KVM && ./fetch-macOS-v2.py
```

Dort macOS 26 Tahoe wählen. Bietet das Skript Tahoe nicht an, liefert
OpenCores `macrecovery.py` das Tahoe-Recovery-Image. Das Image in ein
Rohformat wandeln:

```bash
cd ~/OSX-KVM && qemu-img convert BaseSystem.dmg -O raw BaseSystem.img
```

Erster Start mit Installer:

```bash
LB_INSTALLER=$HOME/OSX-KVM/BaseSystem.img tools/vm/lunarbridge-vm.sh run
```

Vom zweiten Rechner aus den Tunnel öffnen und mit einem VNC-Client
`localhost:5901` aufrufen:

```bash
ssh -L 5901:127.0.0.1:5901 benutzer@laptop
```

Im Installer mit dem Festplattendienstprogramm die 128-GB-Platte als APFS
formatieren und macOS installieren. Danach ohne `LB_INSTALLER` starten.

Das Skript `tools/vm/lunarbridge-vm.sh run`:
- Nimmt OVMF, OpenCore-Image und SMC-Schlüssel aus dem OSX-KVM-Ordner
  (`LB_OSX_KVM`, Standard `~/OSX-KVM`). Der Schlüssel wird nicht in diesem
  Repository gespeichert.
- Legt VM-Zustand, eigene Kopie der OpenCore-Platte, macOS-Platte und Log
  unter `~/.local/share/lunarbridge-vm` ab (`LB_STATE`). Änderungen an der
  OpenCore-EFI bleiben so erhalten.
- Bindet die VM mit `taskset` an die P-Kerne und gibt ihr ebenso viele
  gleichartige virtuelle Kerne. macOS sieht keine Hybrid-CPU.
- Hängt die GPU hinter einen eigenen PCIe-Root-Port, ohne Option-ROM und
  ohne OpRegion. Das Bild kommt von der emulierten VMware-SVGA. LunarBridge
  braucht keine Anzeige, nur BAR-Zugriff und DMA.
- Leitet Port 2222 des Hosts auf SSH im Gast weiter (im Gast unter
  Systemeinstellungen, Allgemein, Freigaben „Entfernte Anmeldung“ einschalten).
- Schreibt die serielle Ausgabe nach `serial.log`.

Weitere Einstellungen: `LB_MEM` (Standard `8G`), `LB_CPU` (CPU-Modell,
Standard `Haswell-noTSX` wie bei OSX-KVM; Lunar Lake hat kein AVX-512, also
keine Server-Modelle), `LB_VNC`, `LB_SSH_PORT`, `LB_GPU`.

## 3. Treiber im Gast bauen und installieren

Kurzweg: Im Gast erledigt ein Skript Build (mit `--guc-load --vm-dma
--debug-log`), Suche der OpenCore-EFI und Installation:

```bash
tools/vm/guest-setup.sh
```

Nach dem Neustart führt ein zweites Skript alle Tests aus (Bring-up,
Speicherprobe, eigener Kernel auf CCS und RCS, `lbrun`) und packt Berichte,
Registry und Kernel-Log in ein Archiv:

```bash
tools/vm/guest-test.sh ~/lnl_guc_70.bin
```

Auf einem echten Hackintosh dasselbe mit `tools/vm/guest-setup.sh --bare-metal`.
Die einzelnen Schritte, falls ein Skript scheitert:

Im Gast Xcode Command Line Tools installieren, dieses Repository und das
[MacKernelSDK](https://github.com/acidanthera/MacKernelSDK) holen und bauen:

```bash
python3 tools/build_native.py --sdk ~/MacKernelSDK --out build/native --guc-load --vm-dma --debug-log
```

`--vm-dma` ist nur für den Gast gedacht. Ohne virtuelle IOMMU gibt es im Gast
keinen Geräte-Mapper, und der Treiber würde DMA sonst ablehnen
(`LBDMAContext` verlangt den Mapper des PCI-Geräts). Mit der Option nimmt er
die Adressen, die der Gastkern sieht. Das ist sicher, weil VFIO die GPU auf
dem Host über die echte IOMMU auf genau den Speicher der VM beschränkt.
`LBAllowUnmappedDMA` im Registry zeigt, ob die Option aktiv ist. Auf echter
Hardware nie verwenden.

Wer den Mapper-Pfad testen will, startet stattdessen mit virtueller VT-d
(`LB_VIOMMU=1`) und baut ohne `--vm-dma`. Ob macOS die von QEMU emulierte
VT-d annimmt, ist ungeprüft.

EFI der VM einhängen. Die OpenCore-Platte ist im Gast die erste Platte:

```bash
diskutil list
```

```bash
sudo diskutil mount disk0s1
```

Dann wie in [INSTALLER.md](INSTALLER.md):

```bash
python3 installer/install_opencore.py install --efi-root /Volumes/EFI/EFI --kext build/native/LunarBridge.kext --enable
```

VM neu starten. Für ein ausführliches Kernel-Log in der OpenCore-Konfiguration
unter `NVRAM`, `7C436110-AB2A-4BBB-A880-FE41995C9F82`, `boot-args` die Werte
`-v keepsyms=1 debug=0x100 serial=3` setzen. Die Meldungen landen dann in
`serial.log` auf dem Host.

## 4. GuC-Firmware und Test

Die Firmware stammt aus `linux-firmware` und liegt auf dem Fedora-Host unter
`/usr/lib/firmware/xe/lnl_guc_70.bin.xz`, auf Ubuntu als `.zst`. Entpacken und
in den Gast kopieren (Gast-SSH über Port 2222):

```bash
xz -dkc /usr/lib/firmware/xe/lnl_guc_70.bin.xz > lnl_guc_70.bin
```

```bash
scp -P 2222 lnl_guc_70.bin benutzer@127.0.0.1:
```

Im Gast:

```bash
sudo python3 tools/collect_macos.py --out bericht --guc-firmware ~/lnl_guc_70.bin --compute-test
```

Ein über OpenCore injizierter Kext bekommt die Firmware nicht als Ressource;
der Sammler lädt sie deshalb über Selektor 10 hoch
([GPU_BRINGUP.md](GPU_BRINGUP.md)). Den Ordner `bericht` und `serial.log`
hier hochladen. Danach lässt sich die VM jederzeit hart beenden
(`quit` auf dem Monitor-Socket oder Prozess beenden) und neu starten.

## Offene Risiken

- **Durchreichung einer Xe2-iGPU:** QEMU kennt Lunar Lake in seinen
  IGD-Sonderfällen nicht. Deshalb hängt die GPU als normales PCIe-Gerät ohne
  diese Sonderfälle im Gast. Ob der Reset beim Öffnen durch VFIO und der
  erste Zugriff im Gast sauber laufen, zeigt erst der Versuch.
- **Stolen Memory:** GuC-WOPCM und GGTT liegen im vom Host-BIOS reservierten
  Speicher. Der Treiber erreicht das GGTT über den BAR und liest
  WOPCM-Register direkt; das sollte im Gast gleich aussehen, ist aber
  ungeprüft.
- **Zustand nach dem Host:** Mit den Kernelparametern fasst Linux die GPU nie
  an. Nach `bind` zur Laufzeit lief vorher xe, und der Bring-up muss mit einer
  bereits geladenen GuC zurechtkommen.
- **Interrupts:** Der Treiber pollt. MSI im Gast spielt deshalb noch keine
  Rolle.
- **macOS-Version:** Der Installer trägt den Kext nur für Darwin 25 (Tahoe)
  ein. Läuft Tahoe mit dem gewählten CPU-Modell nicht, `LB_CPU` anpassen.
