<!-- SPDX-License-Identifier: GPL-3.0-only -->
# Arc 130V: den Linux-Treiber portieren, geformt nach dem letzten kompatiblen Apple-Treiber

Stand: 12. Oktober 2026. Dieses Dokument beschreibt die erste Etappe, in der
Hardwareverträge des Linux-Arc-Treibers **portiert** und nicht nur verglichen
werden. Quellen, Hashes und 85 Zeilennachweise stehen in
[ARC_PORT_SOURCES.json](ARC_PORT_SOURCES.json); der Schnittstellenvergleich,
auf dem die Form aufsetzt, in [ARC_INTERFACE_DIFF.md](ARC_INTERFACE_DIFF.md).

## Warum genau diese Richtung

Apples jüngster Intel-Grafiktreiber ist `AppleIntelICLGraphics`, dazu die zwei
SKU-Displaybundles `AppleIntelICLLPGraphicsFramebuffer` und
`AppleIntelICLHPGraphicsFramebuffer` — Ice Lake, Gen11. Für Gen12, Xe oder Xe2
liefert Apple **keinen** Treiber — die öffentliche Plattformtabelle sagt es
ausdrücklich: Rocket Lake, Alder Lake, Raptor Lake und Arrow Lake fallen
gemeinsam auf `gPlatformGraphicsSupported = false`, und Lunar Lake kommt dort
überhaupt nicht vor. Es gibt deshalb keinen „letzten kompatiblen
Arc-Treiber" von Apple, den man modifizieren könnte: der letzte kompatible
Apple-Treiber ist eine Generation **ohne** Arc-Hardware, und der einzige
Treiber, der Arc 130V wirklich beschreibt, ist der Linux-Xe-Treiber.

Daraus folgt die Arbeitsteilung dieser Etappe:

* **Form** (was macOS erwartet) kommt vom letzten kompatiblen Apple-Treiber und
  vom Kernelkontrakt: ein `IOService` mit `IOUserClient`, feste geprüfte
  Strukturgrößen, kein Render-Node, kein Syncobj, begrenzte Waits, Speicher
  über `IOMemoryDescriptor`/`IODMACommand`.
* **Inhalt** (was die Hardware verlangt) kommt aus dem Linux-Arc-Treiber:
  PAT-Werte, Registerfolgen, Kontextlayout, Ring- und Deskriptorkodierung.

Portiert wird also der Linux-Treiber, aber in der Gestalt, die der
Apple-Gen11-Treiberpfad vorgibt. Kein Apple-Binary wird gelesen, kein
Linux-Quelltext eingebettet: jeder Wert ist eigener C++-Code mit Nachweis.

## Was in dieser Etappe portiert wurde

| Linux-Stelle | Portiertes Modul | Was die Portierung ändert |
| --- | --- | --- |
| `xe_pat.c`: `xe2_pat_table`, `_PAT_INDEX`, `program_pat`/`program_pat_mcr`, `xe_pat_init_early` | `gpu-prototype/lb_xe2_pat.*` | Aus Funktionszeigern und MMIO-Aufrufen wird ein geordneter Schreibplan mit 33 Einträgen plus Lesekontrolle. Der Plan schreibt nichts; der Aufrufer hält Forcewake, besitzt die BAR und prüft das Ergebnis. |
| `xe_lrc.c`, `regs/xe_lrc_layout.h`, `regs/xe_engine_regs.h`, `xe_vm.c`, `instructions/xe_mi_commands.h` | `gpu-prototype/lb_lrc.*` | Aus einer GEM-Allokation mit `iosys_map`-Zugriffen wird ein Layout plus zehn Kontextimage-Dword-Schreibvorgänge, Ringsteuerwort, PPGTT-Wurzeleintrag, erste Ringinstruktion und Kontextdeskriptor in Speicher, den die Kext selbst besitzt. |
| `xe_pt.c`: `xe_pt_create`, `xe_pt_populate_empty`, `xe_pt_stage_bind_entry`; `xe_vm.c`: `xelp_pde_encode_bo`, `xe_vm_pdp4_descriptor`; `xe_pci.c`: `XE2_GFX_FEATURES` | `gpu-prototype/lb_ppgtt.*` | Aus Buffer-Objekten pro Tabellenebene wird ein begrenzter Pool vom Aufrufer gemappter 4-KiB-Seiten, in dem der Port den fünfstufigen Baum aufbaut. Dazu ein Walker, der die kodierten Einträge wie die GPU auflöst, und eine vollständige Strukturprüfung als Lesekontrolle. |
| `xe_guc.c`: `guc_write_params`, `guc_prepare_xfer`, `guc_xfer_rsa`, `guc_wait_ucode`, `guc_load_done`; `xe_uc_fw.c`: `uc_fw_xfer`; `xe_wopcm.c`; `xe_mocs.c` | `gpu-prototype/lb_guc_load.*` | Aus sechs Funktionen mit direkten MMIO-Zugriffen wird eine geordnete Schrittliste (Schreiben, Read-Modify-Write, Schreiben mit Lesekontrolle, DMA-Poll, Statuspoll) plus Klassifikator und Auswertung dessen, was ein nativer Ausführer beobachtet hat. |
| `xe_lrc.c`: `lrc->desc` | `lb_arc_interface_queue_registration` | Die Anfrage trägt jetzt die **GGTT-Adresse** (`lrcGpuAddress`); den Deskriptor setzt der Port zusammen. Vorher hätte ein Client Privilege- und Addressing-Mode-Bits selbst bestimmen können. |

### PAT: 33 Schreibvorgänge, zwei Bereiche, ein Index

`_PAT_INDEX(i)` ist nicht linear: Indizes 0..7 liegen ab `0x4800`, Indizes
8..31 ab `0x4848`, dazwischen liegen `_PAT_ATS` (`0x47FC`) und `_PAT_PTA`
(`0x4820`). Der Port rechnet beide Bereiche nach und verifiziert sie gegen
`_PICK_EVEN_2RANGES`.

Die 32 Tabellenwerte entstehen aus `XE2_PAT(no_promote, comp_en, l3clos,
l3_policy, l4_policy, coh_mode)` mit `NO_PROMOTE` = Bit 10, `COMP_EN` = Bit 9,
`L3_CLOS` = Bits 7:6, `L3_POLICY` = Bits 5:4, `L4_POLICY` = Bits 3:2,
`COH_MODE` = Bits 1:0. Upstream definiert 28 Einträge; die Indizes 16 bis 19
sind reserviert und werden ausdrücklich mit der Null-Kodierung programmiert
(maximales Caching, minimale Kohärenz). Daraus ergeben sich unter anderem:

| Index | Bedeutung | Wert |
| --- | --- | --- |
| 2 | Write-Back, kohärent (`XE_CACHE_WB`) | `0x00F` |
| 3 | Uncached (`XE_CACHE_NONE`) | `0x03C` |
| 12 | Uncached mit Kompression | `0x23C` |
| 15 | Write-Through (`XE_CACHE_WT`) | `0x614` |
| ATS | `xe2_pat_ats` | `0x00F` |

Index 2 ist genau der Wert, den der [GGTT-Planer](GGTT_BINDING.md) schon als
`LB_GGTT_XE2_WB_PAT_VALUE` kodiert; der Port erzwingt diese Übereinstimmung
jetzt per `static_assert` statt per Kommentar.

**Programmiert heißt nicht nutzbar.** Ein PPGTT-Leaf-Eintrag verteilt fünf
PAT-Bits (3, 4, 7, 62, 61) — daher die 32 Einträge. Ein Verzeichniseintrag
kodiert nur die PAT-Bits 1:0, und ein GGTT-Eintrag trägt ebenfalls nur zwei;
`xe_ggtt.c` setzt dafür ausdrücklich `xe_assert(xe, pat_index <= 3)`. Write-Back
(2) und Uncached (3) sind damit global bindbar, Write-Through (15) und
Uncached-mit-Kompression (12) **nicht**. `lb_xe2_pat_index_spaces()` gibt diese
Erreichbarkeit je Index zurück, der Portbericht trägt `patGgttMaxIndex = 3`,
und der Userspace-Dekoder weist einen Bericht ab, der das anders behauptet.

Eine zweite Korrektur betrifft Forcewake: Im PAT-**Programmierpfad** nimmt
Upstream keinen Wake — jeder `xe_force_wake_get` in `xe_pat.c` steht in einem
Dump-Pfad, weil die Programmierung in der frühen GT-Initialisierung läuft. Die
Wake-Anforderung dieses Ports ist also eine eigene konservative Regel und als
solche im Header vermerkt, keine Upstream-Tatsache.

Weitere portierte Eigenschaften: Der Grafik-GT verlangt Multicast-Schreibzugriffe,
der Media-GT einfache MMIO-Writes. `pat_pta` programmiert Linux nur auf
diskreten Geräten — Lunar Lake ist integriert, ein „discrete"-Aufruf wird
deshalb abgewiesen statt mit einem zusätzlichen Write bedient. Nur
`GRAPHICS_VERx100 == 2004` ist zugelassen: Xe2_HPG 2001 reduziert die Tabelle
über `Wa_16023588340` auf 28 Einträge und braucht seine eigene Qualifikation.

### LRC: Layout, Kontextimage, Deskriptor

| Bereich | Größe | Herkunft |
| --- | --- | --- |
| Ring | Zweierpotenz, upstream 16 KiB | `xe_exec_queue.c`, `xe_execlist.c`, `xe_lrc_ring_space()` |
| PPHWSP | 4 KiB | `LRC_PPHWSP_SIZE` |
| Kontextimage | Render 3 × 4 KiB, Compute 2 × 4 KiB | `xe_gt_lrc_size()` für `GRAPHICS_VER >= 20` |
| WA-BB | 4 KiB | `LRC_WA_BB_SIZE`, am Ende der Allokation |

Gesamtgröße ist `ring + lrc_size + LRC_WA_BB_SIZE`; der PPHWSP folgt dem Ring,
weil `xe_lrc_pphwsp_offset()` genau die Ringgröße zurückgibt. Für Render mit
16-KiB-Ring ergibt das 36.864 Byte, für Compute 32.768 Byte.

Geschrieben werden elf Dwords im Kontextimage, an den Indizes aus
`xe_lrc_layout.h` (jeweils „Registeroffset + 1"):

| Index | Feld | Wert |
| --- | --- | --- |
| 3 | `CTX_CONTEXT_CONTROL` | `0x00090009` (maskiertes Enable von `INHIBIT_SYN_CTX_SWITCH` und `ENGINE_CTX_RESTORE_INHIBIT`) |
| 9 / 5 / 7 | `CTX_RING_START` / `_HEAD` / `_TAIL` | GGTT-Adresse des Rings, 0, Tail |
| 11 | `CTX_RING_CTL` | `(Ringgröße − 4096) \| RING_VALID` |
| 7 | `CTX_RING_TAIL` | 8-Byte-ausgerichtete Spitze, nach dem Prolog 8 |
| 35 / 37 | `CTX_TIMESTAMP` / `_UDW` | 0 (Xe2 hat 64-Bit-Timestamps) |
| 49 / 51 | `CTX_PDP0_UDW` / `_LDW` | PPGTT-Wurzel, Verzeichniskodierung mit PAT 2 |
| 47 | `CTX_ASID` | Adressraumkennung, Xe2 setzt `has_asid` |
| 113 | `RING_MI_MODE` + 1 | Maskiertes Löschen von `STOP_RING`: `lrc_ring_mi_mode()` liefert für Xe2 `0x70`, `reset_stop_ring()` löscht im Dword danach |

Die Ringspitze ist 8-Byte-granular: `RING_TAIL` kodiert sie in `TAIL_ADDR` =
Bits 20:3, Bits 2:0 gehen verloren (`RING_HEAD` ist mit `HEAD_ADDR` = Bits 20:2
dagegen 4-Byte-granular). Upstream löst das in `xe_lrc_write_ring()` mit
`ALIGN(size, 8)` und einem angehängten `MI_NOOP`. Der Ringprolog dieses Ports
besteht deshalb aus **zwei** Dwords — Arbitration-Enable plus NOOP — und der
Builder weist einen nicht 8-Byte-ausgerichteten Tail ab. Eine erste Version
akzeptierte einen 4-Byte-Tail und hätte eine Spitze gesetzt, die das Register
nicht ausdrücken kann.

Die Ringgröße muss eine **Zweierpotenz** sein: `xe_lrc_ring_space()` rechnet
`((head - tail - 1) & (size - 1)) + 1`, was nur dann stimmt. Ein 12-KiB-Ring
wäre seitenausgerichtet und trotzdem falsch; der Builder weist ihn ab.

Der Deskriptor ist `LRC_VALID | (LRC_LEGACY_64B_CONTEXT << 3) | LRC_PRIVILEGE`
plus GGTT-Adresse des PPHWSP, also `Adresse | 0x119`. Das ist der
**GuC-Pfad-Deskriptor**: `xe_guc_submit.c` registriert genau diese Bits,
zerlegt in `hwlrca_lo`/`hwlrca_hi`. Ein Execlist-Pfad würde zusätzlich eine
Software-Kontextkennung in `XEHP_SW_CTX_ID` (Bits 54:39, Kennung 0 ist dem
Kernelkontext vorbehalten) einfügen — ein Fenster, das die Engine-Instanz-Bits
der Pre-1250-Generationen überdeckt. Die oberen Deskriptorbits sind also nicht
frei; `lb_lrc_descriptor()` hält dieses Fenster leer und weist eine Adresse ab,
die hineinreichen würde. Engine-Klasse und
-Instanz gehören **nicht** hinein: Upstream setzt sie nur unter
`GRAPHICS_VERx100 < 1250`, Lunar Lake ist 2004. Die erste Ringinstruktion ist
`MI_ARB_ON_OFF | MI_ARB_ENABLE` = `0x04000001`.

Ebenfalls noch offen, von der Gegenprüfung benannt: die Execlist-Submitfolge
(`RCU_MODE` mit `RCU_MODE_CCS_ENABLE` für Compute, `wmb()` vor den
MMIO-Schreibzugriffen, `RING_HWS_PGA`), der Parallel-Scratch-Bereich im PPHWSP
samt GuC-Workqueue, und die Laufzeit-Ringzugriffe (`ring_space`, `ring_head`,
`ring_is_idle`), die ein Dispatcher spiegeln muss.

Der `STOP_RING`-Eintrag kam aus der Gegenprüfung: `empty_lrc_data()` ruft
`reset_stop_ring()`, und genau diesen „von Null gebauten" Pfad modelliert
dieser Port — ohne das Löschen könnte ein Kontext mit gestopptem Ring
restauriert werden. Da hier kein Save/Restore-LRI-Strom emittiert wird, trägt
das Dword ausschließlich dieses maskierte Löschen.

**Nicht portiert, mit Begründung:** Indirect Ring State (kein Graphics-Descriptor
setzt `has_indirect_ring_state` an diesem Pin — der Port weist die Variante
ausdrücklich ab), Indirect-Context-Page (`gt_engine_needs_indirect_ctx()` ist
dort konstant falsch), der Inhalt der WA-BB (die Seite wird reserviert, nichts
emittiert), die `set_offsets()`-Registerlisten für Save/Restore, MSI-X-Kontextfelder
sowie PXP, Run-Alone, OA und Parallel-Submission.

### PPGTT: fünf Ebenen für 48 Bit, Wurzel aus der echten Tabelle

`graphics_xe2` setzt `va_bits = 48` und `vm_max_level = 4`. Die Wurzel ist
also eine Ebene-4-Tabelle, von der unterhalb von 2^48 nur Slot 0 erreichbar
ist (`xe_pt_shift(4) = 48`); darunter folgen die Ebenen 3 bis 0 mit je 512
Einträgen. Ohne Scratch-Seite füllt Linux neue Tabellen mit Nullen
(`xe_pt_populate_empty`), und genau so arbeitet der Port.

`lb_ppgtt_init` nimmt einen Pool von 5 bis 64 Seiten entgegen — DMA-Adressen
plus CPU-Sicht —, nullt ihn und macht Seite 0 zur Wurzel. `lb_ppgtt_bind`
übernimmt die Blatteinträge unverändert aus `lb_vm_stage_ptes`, legt fehlende
Tabellen aus dem Pool an und ist Alles-oder-nichts: Ein belegtes Blatt, ein
zu kleiner Pool oder ein Blatt mit Bits außerhalb eines einfachen
4-KiB-Mappings (`DM`, `NULL`, `PS64`, `AE`, reservierte PAT 16 bis 19) wird
vor dem ersten Schreibzugriff abgewiesen. Ein Blatt, das auf eine
Tabellenseite des Pools zeigt, wird ebenfalls abgewiesen — sonst könnte die
GPU ihren eigenen Baum umschreiben.

Zwei Abweichungen sind eigene Regeln, keine Upstream-Fakten: Jeder
Verzeichniseintrag trägt PAT 2 (Write-Back), während Linux Zwischeneinträge mit
den unteren zwei PAT-Bits der ersten VMA kodiert; und Riesen-, Kompakt- und
Scratch-Einträge werden gar nicht erzeugt. Der Wurzeleintrag ist genau der,
den `lb_lrc_build` als `PDP0` ins Kontextimage schreibt — das prüft ein Test,
statt eine Testadresse einzusetzen.

Die Lesekontrolle ist doppelt: `lb_ppgtt_translate` dekodiert jeden
Verzeichniseintrag und akzeptiert nur die kanonische Kodierung einer genutzten
Tabelle genau eine Ebene tiefer; `lb_ppgtt_verify` läuft iterativ (ohne
Rekursion auf dem Kernelstack) über den ganzen Baum und meldet Zyklen,
falsche Ebenen, Einträge außerhalb des Pools, Wurzelslots jenseits von 48 Bit
und verlorene Blätter mit Tabelle und Slot. Unabhängig davon dekodiert der Test
die rohen Tabellenbytes mit den aus `xe_gtt_defs.h` gelesenen Bitpositionen
selbst.

### GuC-Ladefolge: ein Plan, den ein Ausführer abarbeitet

Linux lädt die GuC über `xe_wopcm_init()`, `guc_write_params()`,
`guc_prepare_xfer()`, `guc_xfer_rsa()`, `uc_fw_xfer()` und `guc_wait_ucode()`.
`lb_guc_load_plan` macht daraus eine Liste von höchstens 96 Schritten in genau
dieser Reihenfolge:

1. WOPCM: Lunar Lake ist integriert und kein Meteor Lake, also 2 MiB. Ohne HuC
   liegt die GuC-Partition bei 16 KiB, ihre Größe ist der Rest bis unter die
   36 KiB Kontextreserve, auf 4 KiB abgerundet. Größe und Offset werden
   geschrieben und **zurückgelesen**. Hat das BIOS die Partition bereits
   gesperrt, bleibt sie und wird gegen 8 MiB geprüft; ein halb gesperrtes
   Registerpaar weist der Port ab (eigene Regel, Linux würde neu schreiben).
2. `SOFT_SCRATCH(0) = 0`, dann die 14 Parameterdwords. Deren Inhalt (Log, ADS,
   Workarounds, Feature- und Device-ID-Flags) ist noch nicht portiert; der Plan
   trägt die Werte des Aufrufers und meldet das als fehlende Qualifikation.
3. `GUC_SHIM_CONTROL` mit Read-Cache-, SRAM-, WOPCM- und Clock-Gating-Bits plus
   MOCS-Index 3 (Xe2), `GT_PM_CONFIG` mit Doorbell-Enable, und
   `ARAT_EXPIRED_INTRMSK` in `PMINTRMSK` gelöscht.
4. RSA: ein Schlüssel über 256 Byte wird per GGTT-Adresse übergeben, einer mit
   genau 256 Byte über die 64 Scratch-Register; kürzer weist der Port ab, wie
   `guc_xfer_rsa()` mit `-ENOMEM`.
5. DMA: CSS-Header plus uCode aus dem GGTT nach WOPCM `0x2000`, `DMA_CTRL` als
   Masked-Write mit `UOS_MOVE | START_DMA`, Poll auf `START_DMA = 0` mit
   100 ms, danach `UOS_MOVE` wieder aus.
6. `GUC_STATUS`-Poll bis zu einem Endzustand, drei Sekunden wie im
   Release-Build.

Die Firmware wird dabei selbst mit `lb_guc_parse_css` geparst, nicht vom
Aufrufer übernommen, und muss im GGTT oberhalb der größten WOPCM und unterhalb
von `GUC_GGTT_TOP` liegen. `lb_guc_load_status` klassifiziert jeden
Statuswert exakt wie `guc_load_done()`; `lb_guc_load_evaluate` nimmt die
Beobachtungen eines Ausführers (Lesewerte, DMA-Status, letzter Status, jeweils
mit Dauer) und nennt den ersten fehlgeschlagenen Schritt.

`lb_guc_load_execute` arbeitet den Plan über `LBRegisterIO` ab und nutzt
dieselbe Bewertung wie die Auswertung. Er verweigert ohne gehaltenen
Forcewake-Lease (`NotAwake`), lehnt jeden Schritt außerhalb der
GuC-Laderegister vor dem ersten Zugriff ab (`Policy`), wertet `0xFFFFFFFF`
als verlorenes Gerät (`IO`), begrenzt jeden Poll auf Timeout/1 ms + 2 Runden,
erkennt eine rückwärts laufende Uhr (`Clock`) und schreibt nach einem
DMA-Timeout trotzdem noch das Löschen von `UOS_MOVE`, wie `uc_fw_xfer`.

## Verifikation

| Nachweis | Umfang |
| --- | --- |
| `tests/test_arc_port.py` | 31 Tests: **jeder** erwartete Wert wird aus den gepinnten Intel-Quellen geparst und gegen das kompilierte Modul geprüft — alle 32 Tabellenwerte, alle 32 Registeroffsets, die Cache-Indizes, Layout, Dword-Offsets, Steuerworte, Deskriptor, PDE und Ringinstruktion; dazu die Bundle-Form des Apple-Vorbilds |
| `tests/test_ppgtt.py` | 19 Tests: Ebenenzahl, VA-Breite, Verzeichnis- und Blattbits aus den gepinnten Quellen; Bindungen aus echten `lb_vm_stage_ptes`-Einträgen, unabhängiger Python-Walker, 120 Zufallsbindungen gegen ein Modell, Abweisungen ohne Seiteneffekt, erkannte Manipulationen |
| `tests/test_guc_load.py` | 19 Tests: Register, Felder, Reihenfolge, WOPCM-Aufteilung, MOCS-Index, Timeouts und alle Statuscodes aus den gepinnten Quellen; der erwartete Plan wird aus diesen Fakten neu gebaut und Schritt für Schritt verglichen; alle 32 768 Kombinationen aus Ukernel- und Boot-ROM-Code klassifiziert; jede Fehlerart benennt ihren Schritt; der Ausführer gegen ein simuliertes GT: voller Lauf schreibt exakt den Plan, ohne Forcewake und bei fremden Registern kein Zugriff, WOPCM ohne Latch, DMA-Timeout mit UOS_MOVE-Löschung, Statusfehler, Statustimeout, IO-Fehler, Uhr rückwärts |
| `tests/test_arc_interface.py` | 52 Tests, einschließlich der vom LRC-Port zusammengesetzten GuC-Registrierung und des Portberichts von Selector 9 |
| `tests/test_interface_diff.py` | 13 Tests des Schnittstellenvergleichs gegen dieselben Pins |
| `tests/test_kernel_build_contract.py` | Kernelflags und Quellenzahl des Kextbuilds, jetzt 16 Kernelquellen |
| `.github/workflows/interface-diff.yml` | Linux-CI: Quellen holen, Module bauen, alle fünf Suiten |
| `.github/workflows/native-build.yml` | Intel-macOS-CI: beide Module in der Host-Bibliothek und im Kextbuild |

Ein Transkriptionsfehler im Port fällt damit im Test auf, nicht erst am Gerät:
Die Erwartungswerte stehen nicht im Test, sondern werden aus `xe_pat.c`,
`xe_lrc.c`, `xe_lrc_layout.h`, `xe_engine_regs.h`, `xe_mi_commands.h`,
`xe_instr_defs.h`, `xe_gtt_defs.h`, `xe_vm.c`, `xe_pt.c`, `xe_pci.c`, `xe_guc.c`,
`xe_uc_fw.c`, `xe_wopcm.c`, `xe_mocs.c`, `xe_guc_fwif.h` und `guc_errors_abi.h` gelesen.

## Die Spiegelung des Apple-Bundles: Stand und offene Punkte

Apple teilt die ICL-Generation in **drei** getrennte Kexte unter
`/System/Library/Extensions`: einen Accelerator (`AppleIntelICLGraphics`) und
zwei SKU-Framebuffer. Die Aufteilung ist nicht symmetrisch: LP ist der primäre,
HP der optionale Slot (`currentFramebuffer` gegen `currentFramebufferOpt`).
Coffee Lake hat übrigens kein eigenes Accelerator-Bundle, weil es den
Kaby-Lake-Accelerator mitbenutzt — nicht, weil Apple framebufferlose Treiber
ausliefert.
Der Mach-O-Name jedes Bundles ist die Bundle-ID ohne das Präfix
`com.apple.driver.Apple`. ICL ist die einzige Generation dieser Liste mit zwei
Framebuffer-Bundles für einen Accelerator.

Diese Kext besetzt genau den Platz der Accelerator-Hälfte: eine Personality
mit `IOClass = LunarBridgePCI` auf `IOProviderClass = IOPCIDevice`,
`IOMatchCategory = LunarBridgeDiagnostic`, und `OSBundleLibraries` nennt
`com.apple.iokit.IOPCIFamily` plus die KPIs — **kein** `IOGraphicsFamily`.

Eine zweite, gespiegelte Framebuffer-Personality bräuchte eine eigene Klasse,
eine eigene Match-Kategorie, die zusätzliche `IOGraphicsFamily`-Abhängigkeit
und eine `IOFramebuffer`-Unterklasse mit ihren **acht** rein virtuellen
Methoden. Der veröffentlichte Header ist dafür nicht ausreichend: seine eigenen
Includes (`IOGraphicsDevice.h`, `IOFramebufferShared.h`,
`IOFramebufferPrivate.h`) sind nicht öffentlich. Eine solche Unterklasse ließe
sich aus veröffentlichtem Material also nicht einmal übersetzen. Die
Displayhälfte bleibt deshalb bewusst unbesetzt, statt eine Personality
anzumelden, die einen Displaypfad behauptet, den sie nicht bedienen kann.
Drei Tests in `tests/test_arc_port.py` halten diesen Stand fest: die
ICL-Dreiteilung, die acht nicht erfüllbaren Methoden und die eine Personality
ohne Display-Abhängigkeit.

## Beobachtbar am Gerät

Der Port wäre sonst toter Code in der Kext. Selector 9 veröffentlicht deshalb
einen 112-Byte-Bericht: PAT-Eintragszahl und Schreibanzahl, ATS-Offset und
-Wert, die vier Cache-Indizes, Ringgröße, Kontext- und Ringsteuerwort,
Imageseiten und Gesamtgrößen für Render und Compute sowie die
Deskriptorvorlage `0x119`. `tools/collect_macos.py` liest ihn als
`arc_port_plan` mit, `tools/lb_wire.py` weist einen Bericht ab, der von den
Portwerten abweicht oder programmierte Hardware behauptet, und Trace-Ereignis
63 hält die Abfrage fest. Damit lässt sich an der geladenen Kext prüfen, was
sie programmieren *würde* — und später gegen eine echte Lesekontrolle stellen.

## Grenzen

Nichts davon programmiert Hardware. Der PAT-Plan hat kein Register geschrieben,
das Kontextimage liegt in CPU-Speicher, kein GGTT-Eintrag ist gesetzt, keine
Firmware authentifiziert, keine Queue registriert, kein Fence abgeschlossen.
Jede erzeugte Struktur meldet ihre fehlenden Qualifikationen; `hardwareBound`,
`gpuExecuted` und `metalVerified` bleiben 0. Die Kext lädt weiterhin nicht
nachweisbar, und ein Metal-Gerät existiert nicht.

## Nächste Schritte

1. Selector für eine PAT-Lesekontrolle: 33 Register unter dem bestehenden
   MMIO-Opt-in lesen und mit `lb_xe2_pat_check_readback` vergleichen. Das ist
   die erste Messung, die den Port am Zielgerät bestätigen oder widerlegen kann.
2. LRC-Allokation an den Geräte-DMA-Mapper und den GGTT-Planer binden, damit
   die GGTT-Adressen im Deskriptor echte Reservierungen sind.
3. ~~PPGTT-Wurzel wirklich aufbauen~~ — erledigt in `lb_ppgtt.*`, im
   CPU-Speicher. Offen bleiben die Pool-Seiten aus dem Geräte-DMA-Mapper, die
   Sichtbarkeit der Tabellenschreibzugriffe für die GPU und die
   TLB-Invalidierung nach jeder Bindung.
4. ~~GuC-Ladefolge portieren~~ — als Plan erledigt in `lb_guc_load.*`. Der Ausführer
   `lb_guc_load_execute` steht (Forcewake-Pflicht, Registerfilter, begrenzte
   Polls). Offen sind seine Verdrahtung im Kext hinter der Opt-in-Probe, die
   Ausführung des PAT-Plans, die Parameterinhalte (ADS, Log,
   Workarounds), dann CT-Puffer, Registrierung und Submit mit echtem
   Fenceabschluss.
5. Erst danach die Display- und Metal-Seite, für die der öffentliche
   IOAccel-Vertrag nicht ausreicht. Welche Klassen, Familienabhängigkeiten und
   IOKit-Methoden dort gebraucht werden, lässt sich aus dem letzten
   kompatiblen Apple-Treiber erheben — Werkzeug, Grenzen und rechtlicher Rahmen
   stehen in der [Apple-Treiberanalyse](APPLE_DRIVER_ANALYSIS.md).
