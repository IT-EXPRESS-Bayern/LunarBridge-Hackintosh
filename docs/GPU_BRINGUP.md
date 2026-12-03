# Nativer Arc-130V-Anschluss und eigener Xe2-Shader

Der erste Versuch wird ausdrücklich **ohne Firmware-UEFI-Secure-Boot** vorbereitet. Die Profilauswahl steht im separaten OpenCore-Modul, das derzeit nicht veröffentlicht ist. Sie ersetzt weder die native Kext-Zulassung noch den fehlenden Grafikstapel. Die externe SSD und Windows-Startauswahl bleiben das Ziel.

| Stufe | Implementierung und bestätigte Prüfung |
| --- | --- |
| Eigener Xe2-Rechenkern | Unter Windows auf der tatsächlichen Arc 130V kompiliert und einmal ausgeführt; 64/64 Ergebniswerte korrekt, eigener ISA-/SPIR-V-Code und Relokationen extrahiert |
| Native Register-Anbindung | IOKit-Adapter für genau `8086:64A0`, Subsystem `144D:C1DD`; als echtes x86_64-macOS-Objekt kompiliert, noch keine native Geräteprobe |
| Main-GT-Aufwecken | Produktions-C++ und nativer Adapter implementiert; 29 Callback- und 43 Adaptertests bestanden, insgesamt 52 Adapter-Szenarien; Testdaten ausdrücklich synthetisch |
| Native GPU-Speicherbindung, Firmware und Ausführung | Noch offen; vorhandenes CPU-PTE-Staging ist keine Hardwarebindung |
| Metal, Display und Standby | Noch offen; weder der Windows-Shader noch eine Wake-ACK beweist diese Funktionen |

Der eigene Shaderbaustein samt nachgewiesener Herkunft ist in [gpu-toolchain](../gpu-toolchain/README.md) enthalten. Die tatsächliche historische Probe bleibt an ihren Quellhash gebunden; die danach für öffentliche Nutzung überarbeitete CLI wurde nicht erneut auf Hardware ausgeführt. 37 zusätzliche Offline-Tests prüfen Auswahl, Ergebnisbytes und ELF/Zebin-Grenzen.

## Opt-in-Aufwecken mit kontrolliertem Abbau

`LBEnableForceWakeProbe=true` aktiviert beim Service-Start genau eine Main-GT-Get/Put-Transaktion. Standardmäßig ist die Eigenschaft `false`. Der Adapter überprüft exakte PCI-/Subsystem-/Klassenwerte, PM-Capability, Memory-Decode, Provider-On, PCI-D0, Provider-Open und die vollständige BAR-Abdeckung bis `0x380D90`. Vor jedem Registerzugriff wird der aktuelle Zustand erneut geprüft; er wird nicht automatisch verändert.

`LBEnablePATProgramming=true` (Build-Flag `--pat-program`, schaltet Forcewake-Probe und MMIO-Lesen mit ein) programmiert innerhalb des gehaltenen Wakes die 33 PAT-Register des Grafik-GT über `lb_xe2_pat_execute`: pro Schreib- und Lesezugriff wird `STEER_SEMAPHORE` (`0xFD0`) wie `mcr_lock()` in `xe_gt_mcr.c` höchstens 10 µs ohne Schlafen gepollt und danach mit `1` freigegeben; gelesen wird über `MTL_MCR_SELECTOR` (`0xFD4`) mit Gruppe 0, Instanz 0 und gesetztem `MCR_MULTICAST`. Der Adapter öffnet diese Offsets nur für die Dauer des Laufs. Ergebnis: `LBPATStatus` (0 = programmiert und zurückgelesen), `LBPATProgrammedAndVerified`, `LBPATSemaphoreAcquires`, `LBPATFirstMismatch`.

### GuC-Bring-up (`LBEnableGuCLoad`, Build-Flag `--guc-load`)

Schaltet Forcewake-Probe und PAT mit ein. Nach `start()` fordert der Kext über
`OSKextRequestResource` die Datei `Contents/Resources/lnl_guc_70.bin` an. Sie
wird **nicht** mitgeliefert: Sie stammt aus `linux-firmware` (`xe/lnl_guc_70.bin`,
Intel-Firmwarelizenz) und muss vor dem Laden in das Bundle kopiert werden.
Der Kext-Daemon liefert Ressourcen nur für Kexts mit Bundle auf der Platte; ein
rein über OpenCore `Kernel/Add` injizierter Kext bekommt die Datei so nicht
(`LBGuCBringupStage=1` mit dem `OSReturn` als Status). Dafür gibt es den
Upload über den User-Client (Selektor 10, `LBLoadGuCFirmware`): Der Sammler
legt das Image in den geteilten Puffer und übergibt die Länge; der Kern kopiert
es vor jeder Verwendung in eigenen Speicher. Pro Dienst läuft genau ein
Bring-up.

```bash
sudo python3 tools/collect_macos.py --out bericht --guc-firmware lnl_guc_70.bin --submit-test
```

`--submit-test` schreibt danach einen nicht privilegierten Batch an den Anfang
des Client-Puffers (`MI_STORE_DATA_IMM` von `0x4c420007` an
`0x1_0010_0800`, also in denselben Puffer bei Byte `0x800`), ruft Selector 4
auf und liest den Wert zurück (`submit_test.gpu_store_observed`). Der
`--guc-load`-Build schaltet dafür auch `LBEnableDMAPreparation` ein.

Ohne zweiten Hackintosh lässt sich das auch in einer macOS-VM mit
durchgereichter GPU testen: [VM_PASSTHROUGH.md](VM_PASSTHROUGH.md).

Ablauf in genau einer Sitzung unter dem gehaltenen Haupt-GT-Wake:

1. Image in einen seitenweise ausgerichteten Puffer kopieren, über den
   Geräte-Mapper des PCI-Providers mappen (`LBDMAContext`), PAT2-Quell- und
   globale GGTT-Arena bei `0xFE000000` vorbereiten (`lb_ggtt_bind_prepare`).
2. BAR mit vollem GSM mappen, Preflight, GMD-Grafikversion muss 20.04 sein.
3. Forcewake holen, PAT programmieren und zurücklesen.
4. GGTT-Einträge schreiben (`lb_ggtt_execute`, verweigert bei belegten Zeilen),
   Barriere, TLB-Invalidierung.
5. WOPCM-Register lesen, Ladeplan bauen, `lb_guc_load_execute` ausführen.
6. Forcewake immer freigeben, Mapping schließen.

Von den 14 Bootparametern sind wie in `guc_init_params()` für den ersten Lauf
`LOG_PARAMS`, `DEBUG = GUC_LOG_DISABLED`, `DEVID = 0x64a0 << 16 | Revision`
und `ADS` gesetzt; `FEATURE` und `WA` bleiben wie in Linux null. Der Logpuffer
folgt seitenweise ausgerichtet hinter der ADS (`lb_guc_log_param`): eine Seite
Zustandsköpfe, Crash 8 KiB und Debug 64 KiB wie im Nicht-Debug-Linux, Capture
abweichend 4 KiB statt 1 MiB (die minimale ADS meldet keine Capture-Listen, und
der gesamte Bring-up-Puffer ist auf 1 MiB begrenzt), also `LOG_PARAMS =
logGgtt | 0x3d3`. Nach dem Lauf stehen die drei gepackten 36-Byte-Zustände
`guc_log_buffer_state` (Crash, Debug, Capture; Lese-/Schreibzeiger, Größe,
Flush- und Überlaufzähler) als `LBGuCLogState` im Bericht, solange der Puffer in
Quarantäne gehalten wird.

Mit dem PAT-Opt-in liest der Kext im selben Wake vor der PAT-Programmierung
die Fuse-Topologie des Grafik-GT wie `xe_gt_topology_init()` und
`read_compute_fuses_from_reg()` (`lb_gt_topology.*`, nur lesend): `XEHP_FUSE4`
(`0x9114`, CCS-Maske), `MIRROR_FUSE3` (`0x9118`, L3-Knoten und Bankmuster),
`XELP_EU_ENABLE` (`0x9134`, ein Bit je SIMD16-EU), Geometrie- und
Compute-DSS (`0x913c`, `0x9144`). Bericht: `LBGTTopology` (roh und
abgeleitet), `LBGTEUCount`, `LBGTComputeEngines`, `LBGTL3Banks`. Der reine
Forcewake-Probe bleibt unverändert bei GMD und Forcewake-Paar.

Läuft der uKernel, fragt der Kext wie `xe_guc_hwconfig_init()` zuerst die
hwconfig-Tabelle ab (Stufe 12): `GET_HWCONFIG` (`0x4100`) mit Adresse und Größe
null liefert die Größe, ein zweiter Request kopiert sie in einen eigenen
8-KiB-Bereich hinter dem Log. Die Tabelle steht danach roh als
`LBGuCHwconfig` im Bericht (Größe `LBGuCHwconfigBytes`). Danach folgt wie in
`xe_guc_enable_communication()` die CT-Registrierung (`lb_guc_mmio.*`), noch
unter demselben Wake: ein 136-KiB-CT-Puffer hinter der hwconfig-Tabelle (zwei 2-KiB-Deskriptoren, H2G 4 KiB,
G2H 128 KiB), sechs `HOST2GUC_SELF_CFG`-KLVs (`0x0903`, `0x0902`, `0x0904` für
H2G, `0x0906`, `0x0905`, `0x0907` für G2H) und `HOST2GUC_CONTROL_CTB` mit
`ENABLE`, jeweils als MMIO-HXG-Request wie `xe_guc_mmio_send_recv()`:
Dwords in `VF_SW_FLAG(0..3)` (`0x190240`), Posting-Read, Doorbell
`GUC_HOST_INTERRUPT` (`0x1901f0`), 50 ms Warten auf das ORIGIN-Bit mit einem
Wiederholversuch bei verlorener Antwort, BUSY bis 1 s, RETRY abweichend von
Linux auf 16 Versuche begrenzt. Jeder SELF_CFG muss genau einen KLV bestätigen,
CONTROL_CTB null. Danach wird `SOFT_SCRATCH(15)` (Exception, Crash-Dump)
gelesen und gelöscht. Interrupts werden nicht eingeschaltet; G2H bleibt
gepollt. Stufe 11 (`LBBringupCt`) steht für diesen Schritt.

Als erster CT-Verkehr (Stufe 13, `lb_guc_ct_request`) geht dieselbe
hwconfig-Größenabfrage noch einmal als H2G-Nachricht (Fence 1) durch den
Ring: CTB-Kopf und HXG-Request wie `h2g_write()`, Ring vor Deskriptor-Tail vor
Doorbell (volle Barrieren), dann bis zu 1 s Polling des G2H-Deskriptors wie
`g2h_read()` (Status außer `DISABLED` ist fatal, Head wird nach jeder Nachricht
zurückgeschrieben) bis zur Antwort mit passendem Fence. Die Antwort muss die
per MMIO gemeldete Größe bestätigen. Eine Nachricht, die über das Ringende
liefe, wird verweigert statt wie in Linux mit NOPs aufgefüllt (nur eine
Anfrage pro Lauf). 10 heißt jetzt: GuC geladen, CT aktiv und Roundtrip
bestätigt (`LBGuCCTRoundtrip`); `LBGuCCTExchange` enthält Ergebnis, Fence,
H2G/G2H-Head/Tail, Deskriptorstatus, Nachrichtenzahl und Antwortkopf. Die ADS liegt im selben
DMA-Puffer direkt hinter dem Image (nächste Seite) und wird wie
`xe_guc_ads_populate_minimal()` gefüllt (`lb_guc_ads.*`): Scheduler-Policies
(`dpc_promote_time` 500000 µs, 15 Work-Items, gültig), Mapping-Tabelle komplett
ungültig (32), Doorbells pro SQIDI aus `DIST_DBS_POPULATED` (`0xd08`, unter dem
Wake gelesen) und die Zeiger auf Policies, System-Info und den privaten
Firmwarebereich (Größe aus dem CSS-Header). Die gepackten Strukturoffsets aus
`xe_guc_fwif.h`/`abi/guc_capture_abi.h` wurden gegen eine kompilierte Kopie der
Upstream-Strukturen geprüft (`__guc_ads_blob` ohne Endteil = 21820 Bytes). Ein
erfolgreicher RSA-Check und uCode-Start ist an `LBGuCBootrom`/`LBGuCUkernel`
ablesbar, auch wenn der uKernel danach mangels ADS mit einem Fehlercode stehen
bleibt.

Die vollständige ADS für den zweiten Ladevorgang (`xe_guc_ads_populate`) ist
als reine Werteberechnung vorbereitet (`lb_guc_ads_full_layout`,
`lb_guc_ads_populate_full`): Engine-Masken pro GuC-Klasse (Primär-GT nach
`XE2_GFX_FEATURES`: RCS0, BCS0, BCS8 und CCS0-3 nach FUSE4; Video und GSC
gehören zum Media-GT), Mapping-Tabelle logisch zu physisch, Golden-Context-
Bereich direkt nach dem Blob mit Kontextgrößen für Grafikversion 20 (Render
16 KiB, Compute 12 KiB, sonst 8 KiB) und `eng_state_size` = Größe minus
4480 Bytes. Register-Save/Restore-Listen, Capture-Listen, WA-KLVs und
USM-Queues bleiben leer; das weicht von Linux ab. Nach dem ersten CT-Roundtrip
folgt wie in `xe_uc_load_hw()` der zweite Ladevorgang: GuC-Reset über `GDRST`
(`0x941c`, nur der Wert `GRDOM_GUC`, 5 ms, danach muss `GUC_STATUS` den
MIA-Kern im Reset melden), diese ADS mit der CCS-Maske aus FUSE4 (die Topologie
wird jetzt auch im Bring-up unter dem Wake gelesen), dasselbe Image mit
gesperrtem WOPCM erneut laden, CT mit frischen Deskriptoren registrieren und ein
zweiter Roundtrip (Fence 2). Zwischen Reset und Neuladen wird RCS0 wie in
`hw_engine_init()` vorbereitet: `RING_CMD_CCTL` (MOCS-Index 3), `CSFE_CHICKEN1`
(Priority Mem Read), `HWSTAM`, `HWS_PGA` (eigene Statusseite), `RING_MODE`
ohne Legacy-Modus und `RING_MI_MODE` ohne `STOP_RING`; nur genau diese
Schreibwerte sind erlaubt.

Danach folgt die erste Ausführung: ein Render-Kontext ohne Default-LRC wie
`empty_lrc_data()` (Register-Skelett aus `xe2_rcs_offsets`, Ring 16 KiB,
leere PPGTT-Wurzel, ASID 1), dessen Ring Arbitration-Enable, vier
`MI_COPY_MEM_MEM` (Muster `0x5a3c000i` von Offset `0x100` nach `0x200` der
Zielseite, also GPU-Lesen und -Schreiben über die GGTT) und zuletzt ein
`MI_STORE_DATA_IMM` als Markierung enthält. Erst wenn die Markierung da ist,
werden die kopierten Wörter verglichen (`LBFirstCopiedWords`). Die GuC
bekommt `REGISTER_CONTEXT` (Kontext-ID 1, Klasse Render, Maske 1),
`SCHED_CONTEXT_MODE_SET` mit Warten auf `SCHED_CONTEXT_MODE_DONE` und
`SCHED_CONTEXT` als Fast Requests. Die CPU fragt die Zielseite bis 100 ms ab.
10 heißt nun: der Wert `0x4c420001` steht im Speicher (`LBGPUCommandExecuted`).
Das ist der erste Nachweis ausgeführter GPU-Arbeit, sobald es auf dem Ziel
erscheint.

Hinter der Markierung steht ein zweites `MI_STORE_DATA_IMM` ohne GGTT-Bit:
Es schreibt `0x4c420002` an die virtuelle Adresse `0x1_0000_0300` des
Kontexts. Dafür baut der Treiber in fünf eigenen Seiten einen PPGTT-Baum
(`xe_pt`, Wurzel Stufe 4, Verzeichnisse mit PAT 2) mit genau einem
Write-back-Blatt auf die Zielseite, prüft ihn mit `lb_ppgtt_translate` und
trägt seine Wurzel als PDP0 in den LRC ein. Eine TLB-Invalidierung entfällt,
weil die Wurzel neu ist. `LBPPGTTWriteObserved` heißt: die GPU hat die vom
Treiber geschriebenen Seitentabellen durchlaufen. Ein Fehler dort lässt das
GGTT-Ergebnis (Stufe 10) unberührt; `LBPPGTTResult` ist dann 4 (Timeout) oder
5 (nicht erreicht), `LBPPGTTStatus` der Baustatus (`LBVmResult`).

Danach folgt der erste Speicherverwaltungs-Zyklus wie bei einem `xe_vm`-Rebind:
`lb_ppgtt_unbind` löscht das Blatt, ein neues Blatt zeigt auf eine zweite
Seite (`remap`), und die GuC bekommt `TLB_INVALIDATION` (Aktion `0x7000`,
`FULL`, Heavy-Modus, Cache-Flush, Seqno 1) als Fast Request; der Treiber
wartet auf das Ereignis `TLB_INVALIDATION_DONE` (`0x7001`) mit derselben
Seqno. Dann rückt nur das Tail-Dword im Kontextabbild hinter zwei weitere
Befehle, und ein zweites `SCHED_CONTEXT` lässt die GPU `0x4c420003` über
dieselbe virtuelle Adresse und `0x4c420004` als GGTT-Markierung an Ziel + 4
schreiben. `LBRemapStep`: 1 umgebunden, 2 invalidiert, 3 erneut eingereicht,
4 Markierung gesehen, 5 Wert in der neuen Seite und alte Seite unverändert.
`LBTLBInvalidationVerified` heißt: Umbinden, TLB-Invalidierung und erneute
Einreichung funktionieren; eine veraltete Übersetzung würde die alte Seite
überschreiben (`LBRemapStaleValue`).

Als dritte Einreichung läuft ein Job in genau der Form, die jede spätere
Arbeit (auch Metal-Befehlspuffer) haben wird: eine Batch-Seite wird an
`0x1_0000_1000` gebunden und enthält ein `MI_STORE_DATA_IMM` (`0x4c420005`
an `0x1_0000_0400`, also in die umgebundene Seite) und `MI_BATCH_BUFFER_END`.
Der Ring bekommt die Folge aus `__emit_job_gen12_render_compute()`
(`xe_ring_ops.c`): Zeitstempel-Kopie, Preparser aus, `PIPE_CONTROL`-
Invalidierung (mit TLB-Invalidierung nach dem Rebind), Preparser an,
Start-Seqno, `MI_BATCH_BUFFER_START` über die PPGTT, Render-Cache-Flush,
`PIPE_CONTROL` mit der Seqno ins PPHWSP, User-Interrupt und unterhalb von B0
(GMD-Revid < 4) `Wa_16020292621`. Die CPU fragt die Seqno im PPHWSP ab wie
der Linux-Fence. `LBJobStep`: 1 gebunden, 2 eingereicht, 3 Seqno gesehen,
4 Batch-Wert und Start-Seqno stimmen. `LBBatchJobCompleted` heißt: ein
Batch-Puffer aus dem eigenen Adressraum ist vollständig gelaufen.

Die erste per Fuse vorhandene Compute-Engine (CCS) wird vor dem Reload wie
RCS0 eingeschaltet: zuerst `RCU_MODE` `CCS_ENABLE` (maskiert, wie
`xe_hw_engine_enable_ring()`), dann dieselben sieben Schreibzugriffe an ihrer
eigenen Basis (alle Regeln für 20.04 tragen `ENGINE_BASE` ohne Engine-Klasse).
Mit nur einer CCS ist `xe_gt_ccs_mode_enabled()` falsch: kein `CCS_MODE`.
Direkt nach den RCS0-Schreibzugriffen folgen die DSS-gesteuerten
EU-Workarounds, die Linux für 20.04 in die `reg_sr` der ersten Render-/
Compute-Engine legt: `HALF_SLICE_CHICKEN7`, `ROW_CHICKEN4`, `ROW_CHICKEN3`,
`TDL_TSL_CHICKEN`, `ROW_CHICKEN` maskiert, `LSC_CHICKEN_BIT_0` und dessen
oberes Dword per Read-Modify-Write aus einem Unicast-Lesezugriff, unterhalb
von B0 zusätzlich `HALF_SLICE_CHICKEN5` und `TGM_WRITE_EOM_FORCE`. Jeder
Schreibzugriff läuft als Multicast unter dem Steering-Semaphor; die
Rücklesung lenkt `MTL_MCR_SELECTOR` auf den ersten vorhandenen DSS (Gruppe =
DSS / DSS-pro-Gruppe aus hwconfig `MAX_SUBSLICES`/`MAX_SLICES`, sonst 4).
`LBEUWorkaroundsVerified` heißt: alle Bits stehen in der Rücklesung.
Nach dem Render-Job baut der Treiber einen zweiten Kontext auf derselben
PPGTT (`xe2_xcs_offsets`, Kontext-ID 2, GuC-Klasse Compute, logische Maske
1), registriert, aktiviert und plant ihn und lässt die Batch-Seite, jetzt mit
`0x4c420006` an `0x1_0000_0500`, als Compute-Job laufen.
`LBCCSStep`: 1 Kontext gebaut, 2 registriert, 3 aktiviert, 4 eingeplant,
5 Seqno gesehen, 6 Wert stimmt. `LBComputeJobCompleted` heißt: die
Compute-Engine führt Arbeit aus dem eigenen Adressraum aus.

Vor dem Compute-Job läuft auf dem Render-Kontext das Programm aus
`emit_wa_job()` (`xe_gt.c`): eine `MI_LOAD_REGISTER_IMM` mit allen maskierten
Kontext-Workarounds aus `lrc_was` für 20.04 (Wa_14019386621 `VF_SCRATCHPAD`,
Wa_14019877138/14019988906 `XEHP_PSS_CHICKEN`, Wa_18033852989
`COMMON_SLICE_CHICKEN1`, Wa_14021567978 `CHICKEN_RASTER_2`, Wa_14020756599
`WM_CHICKEN3`, Wa_14021490052 `VFLSKPD`, Wa_15016589081 `CHICKEN_RASTER_1`;
unterhalb von B0 zusätzlich `INSTPM` und das Bit 31 von `FF_MODE`), ein
`MI_MATH`-Read-Modify-Write für `FF_MODE`, `CS_CHICKEN1` Thread-Group-
Preemption falls `XEHP_FUSE4` `CFEG_WMTP_DISABLE` gesetzt ist, und die 50
SVG-State-Header von Wa_14019789679 (322 Dwords, `DRAWING_RECTANGLE_FAST`).
`xe_tuning.c` hat für 20.04 keine LRC-Einträge. Der Batch liegt in der
Batch-Seite und startet ohne PPGTT-Bit aus dem GGTT, also privilegiert wie
eine Kernel-Queue; zur Prüfung speichert er jedes Register per
`MI_STORE_REGISTER_MEM` an `remap + 0x800`. `LBLrcWaStep`: 1 gebaut,
2 eingeplant, 3 Seqno gesehen, 4 alle Bits zurückgelesen
(`LBContextWorkaroundsVerified`). Weil Selector 4 denselben Kontext nutzt,
erben alle Client-Batches diesen Zustand; ein Default-LRC für weitere Kontexte
folgt noch.

Danach bleibt die Render-Queue für Selector 4 (`LBSubmit`) stehen: Kontext,
Ring-Tail, nächste Seqno und TLB-Seqno liegen im Adapter. Jeder Aufruf bindet
die DMA-Seiten des Client-Puffers an `0x1_0010_0000` (L0-Slots 256 bis 511,
höchstens 1 MiB), hängt einen Job in `xe_ring_ops`-Form an den Ring (mit
Umlauf an der Ringgröße), setzt den Tail im Kontext-Image, schickt
SCHED_CONTEXT, wartet höchstens 2 s auf die PPHWSP-Seqno, löst die Bindung und
invalidiert per GuC alle TLBs. Der Batch beginnt bei Byte 0 des Puffers; ohne
`MI_BATCH_BUFFER_END` im Puffer wird der Aufruf abgewiesen. `LBUserSubmitStep`:
1 gebunden, 2 eingeplant, 3 Seqno gesehen, 4 entbunden und invalidiert. Jeder
Fehler nach dem Einplanen sperrt die Queue (hängender Kontext). Scheitert die
Invalidierung, gibt der Client seine Seiten nie mehr frei
(`LBUserSubmitPinned`). Wiederholte SCHED_CONTEXT werden gegen den
Scheduler-Kontext vom Ende des Bring-ups kodiert und nicht ins Ledger
übernommen; es hält Registrierung, Aktivierung und Aufräumreserve.

Selector 11 (`LBSubmitCompute`) macht dasselbe auf der Queue der ersten CCS,
die der Bring-up mit `LBComputeJobCompleted` (`ccsStep` 6) verlassen hat:
Kontext 2, eigener Ring und PPHWSP, dieselbe PPGTT und dieselbe TLB-Seqno.
Das ist der Weg, den compute-runtime auf Xe2 für Compute nimmt. Vorher läuft
der Kontext-Workaround-Job auch auf der CCS, wie `xe_gt_record_default_lrcs()`
jede Engine-Klasse vorbereitet: dort nur `CS_CHICKEN1` (Preemption auf
Thread-Group-Ebene), wenn `XEHP_FUSE4` das Mid-Thread-Preemption abschaltet
(`LBCCSWorkaroundStep`, `LBCCSWorkaroundsVerified`).
`LBUserSubmitQueue` nennt die Queue des letzten Aufrufs (0 Render, 1 Compute).

Hängt ein Client-Job (Seqno nach 2 s nicht gesehen), stoppt der Treiber den
Kontext, bevor er die Seiten löst, wie `guc_exec_queue_timedout_job()` in
`xe_guc_submit.c`: `HOST2GUC_UPDATE_CONTEXT_POLICIES` mit Preemption-Timeout
1 µs (`set_min_preemption_timeout()`), `SCHED_CONTEXT_MODE_SET` Disable bis
`MODE_DONE` (der GuC preemptet oder setzt die Engine zurück; ein
`CONTEXT_RESET`-Ereignis unterwegs wird mitgezählt), dann
`DEREGISTER_CONTEXT` bis `DEREGISTER_DONE`. Danach liest der GuC die LRC nicht
mehr. Linux sperrt eine solche Queue; hier baut der Treiber sie nach Entbinden
und TLB-Invalidierung neu: frische LRC an derselben Stelle, Registrierung und
Aktivierung unter derselben GuC-ID mit neuer Epoche, danach auf beiden Queues
noch einmal der Workaround-Job. `LBUserSubmitRecoveryStep`: 1 Policy, 2
deaktiviert, 3 deregistriert, 4 LRC neu, 5 registriert, 6 aktiviert, 7 bereit
(`LBQueueRecovered`); `LBQueueRecoveryCount` zählt die Versuche,
`LBUserSubmitRecoveryExchanges` hält die fünf CT-Austausche. Antwortet der GuC
auf das Disable nicht, bleibt die Queue gesperrt; ein GT-Reset fehlt noch.

Für die Fehlersuche liest der Treiber vor dem Stoppen den Zustand der Engine
(`LBUserSubmitHangState`): 20 Ring- und Fehlerregister aus
`regs/xe_engine_regs.h` (HEAD, TAIL, START, CTL, ACTHD, BBADDR, DMA_FADD,
IPEHR, INSTDONE, EIR, EMR, ESR, Execlist-Status, MODE, HWS_PGA, MI_MODE,
Kontext-Zeitstempel) und `GUC_STATUS`. Dieselben Werte stehen nach jedem
Bring-up für RCS und CCS in `LBRCSState` und `LBCCSState`, ob die Jobs
gelaufen sind oder nicht; der Sammler dekodiert sie (`…Decoded`). Gelesen wird
unter dem Haupt-GT-Wake; ist die Render-Domäne gerade abgeschaltet, können
Werte null sein.

Workarounds aus `xe_wa.c` für Grafik 20.04 nach A0: die beiden
Command-Streamer-Workarounds laufen mit der RCS0-Vorbereitung
(Wa_16023105232 `RING_PSMI_CTL` RC_SEMA_IDLE_MSG_DISABLE, Wa_18032095049/
16021639441 CSB-Reports in `CSFE_CHICKEN1` aus). Für den zweiten Ladevorgang
setzt der Kext wie `guc_init_params_post_hwconfig()` FEATURE = Lite Restore und
WA = DUAL_QUEUE, sobald Compute-Engines gefust sind; SLPC bleibt aus, weil keine
GuC-Leistungssteuerung gestartet wird. Die EU-/LSC-Workarounds (`ROW_CHICKEN*`,
`LSC_CHICKEN_BIT_0*`, `TDL_TSL_CHICKEN`, `HALF_SLICE_CHICKEN7`) betreffen
Shader-Ausführung, liegen auf DSS-gesteuerten MCR-Registern und folgen mit dem
Compute-Schritt; die LRC-Workarounds laufen als eigener Job (unten), Default-LRCs
fehlen noch.

Vor der GGTT-Bindung und dem ersten GuC-Ladevorgang wird wie in `xe_mocs_init()`
die globale MOCS-Tabelle geschrieben (Stufe 25): 16 Register ab `0x4000` per
Multicast unter demselben Steering-Semaphor wie PAT, Werte aus `xe2_mocs_table`
(0 `0x00c`, 1 `0x10c`, 2 `0x130`, 3 `0x13c`, 4 und alle übrigen `0x100`), danach
gesteuert zurückgelesen und verglichen (`LBMOCSProgrammedAndVerified`).

Die Wartefunktion des Kext akzeptierte bisher nur 1-ms-Schlafschritte, die
GuC-MMIO- und CT-Abfragen warten aber in 10-µs-Schritten: jeder solche Poll wäre
auf der Hardware als IO-Fehler geendet, sobald die Antwort nicht sofort da war.
Kurze Schritte laufen jetzt als begrenzte Warteschleife. Sobald eine GGTT-Zeile geschrieben wurde, werden Image, Mapping und
Bindung nie mehr freigegeben (`LBGuCResourcesQuarantined`).

Eigenschaften: `LBGuCBringupStage` (1 Öffnen/Ressource, 2 Preflight,
3 Identität, 4 Wake, 5 PAT, 6 GGTT, 7 Ladeplan, 8 Laden, 9 Freigabe,
10 fertig mit beiden Ladevorgängen, 11 CT-Registrierung,
12 hwconfig, 13 CT-Roundtrip, 14 GuC-Reset, 15 volle ADS, 16 Neuladen,
17 CT-Registrierung nach dem Neuladen, 18 zweiter CT-Roundtrip, 19 RCS0
vorbereiten (zwischen 14 und 15), 20 Kontext bauen, 21 Registrieren,
22 Scheduling einschalten, 23 Einreichen, 24 Ergebnis abfragen, 25 MOCS
(zwischen 5 und 6)), `LBGuCBringupStatus`, `LBGuCLoaded`,
`LBGuCState`, `LBGuCBootrom`, `LBGuCUkernel`, `LBGuCAuth`, `LBGuCFailedStep`, `LBGuCWopcmSize`,
`LBGGTTPtesWritten`, `LBGGTTOccupiedPTE`, `LBGuCADSAddress`,
`LBGuCDoorbellsPopulated`, `LBGuCLogAddress`, `LBGuCLogState`,
`LBGuCResetGDRST`, `LBGuCResetStatus`, `LBGuCCCSMask`, `LBGuCFullADS`,
`LBGuCReloadState`, `LBGuCReloadFailedStep`, `LBGuCReloadCTStep`,
`LBGuCReloadCTReply`, `LBGuCReloadExchange`, `LBGuCReloaded`,
`LBMOCSStatus`, `LBMOCSProgrammedAndVerified`, `LBEngineMIMode`, `LBFirstContextDescriptor`, `LBFirstSchedulerStatus`,
`LBFirstRegisterExchange`, `LBFirstEnableExchange`, `LBFirstEnableEvent`,
`LBFirstSubmitExchange`, `LBFirstTargetValue`, `LBFirstSubmitElapsedUs`,
`LBFirstCopiedWords`, `LBGPUCommandExecuted`, `LBPPGTTStatus`, `LBPPGTTTables`,
`LBPPGTTRootEntry`, `LBPPGTTValue`, `LBPPGTTResult`, `LBPPGTTWriteObserved`,
`LBRemapStep`, `LBRemapStatus`, `LBRemapValue`, `LBRemapStaleValue`, `LBRemapMarker`,
`LBRemapElapsedUs`, `LBTLBInvalSeqno`, `LBTLBInvalExchange`, `LBResubmitExchange`,
`LBTLBInvalidationVerified`, `LBGraphicsRevid`, `LBJobStep`, `LBJobStatus`, `LBJobSeqno`,
`LBJobStartSeqno`, `LBJobValue`, `LBJobDwords`, `LBJobElapsedUs`, `LBJobExchange`,
`LBBatchJobCompleted`, `LBCCSInstance`, `LBCCSMIMode`, `LBCCSStep`, `LBCCSStatus`,
`LBCCSSeqno`, `LBCCSValue`, `LBCCSElapsedUs`, `LBCCSContextDescriptor`, `LBCCSExchanges`,
`LBComputeJobCompleted`, `LBDSSPerGroup`, `LBDSSSteering`, `LBEUWorkarounds`,
`LBEUWorkaroundsVerified`, `LBFuse4`, `LBLrcWaStep`, `LBLrcWaStatus`,
`LBLrcWaDwords`, `LBLrcWaOffsets`, `LBLrcWaReadback`, `LBLrcWaExchange`,
`LBContextWorkaroundsVerified`, `LBUserSubmitCount`, `LBUserSubmitStep`,
`LBUserSubmitStatus`, `LBUserSubmitPages`, `LBUserSubmitSeqno`,
`LBUserSubmitObservedSeqno`, `LBUserSubmitStartSeqno`, `LBUserSubmitElapsedUs`,
`LBUserSubmitRingTail`, `LBUserSubmitTLBSeqno`, `LBUserSubmitPinned`,
`LBUserSubmitExchange`, `LBUserSubmitTLBExchange`, `LBUserSubmitCompleted`,
`LBGuCCTAddress`, `LBGuCCTEnabled`, `LBGuCCTStep` (1-3 H2G, 4-6 G2H,
7 Enable, 8 Scratch), `LBGuCCTReply`, `LBGuCCTError`, `LBGuCCTHint`,
`LBGuCScratch15`, `LBGuCHwconfig`, `LBGuCHwconfigBytes`, `LBGuCHwconfigStep`
(1 Größe, 2 Kopie), `LBGuCHwconfigReply`, `LBGuCCTRoundtrip`, `LBGuCCTExchange`.

Die tatsächlichen GMD-Werte müssen Grafik-IP `2004` und Media-IP `2000` ergeben. Ein **tatsächlich gelesener** Media-GMD-Wert null gilt als fused-off. Ein ausgefallener Media-Read wird niemals als null ausgegeben. Unerwartete IPs und All-ones-MMIO werden abgewiesen.

Der Main-GT-Request verwendet Control `0xA188` mit maskierten Werten `0x10001` für Get und `0x10000` für Put. Die ACK stammt von `0xDFC`, Kernelrequestor-Bit 0. Vorhandenes Control- oder ACK-Bit 0 wird als fremde Anforderung behandelt; es wird nicht übernommen oder freigegeben. Andere Requestorbits bleiben erhalten. Get und Put haben jeweils eine 50-ms-ACK-Frist, zusätzlich eine feste Pollgrenze; die Frist wird vor und nach jedem Read kontrolliert. Ein verspäteter ACK bestätigt keinen Erfolg. Thread-Descheduling kann die tatsächliche Laufzeit verlängern; es erzeugt keinen falschen rechtzeitigen ACK.

**Lunar-Lake-Workaround WA15015404425:** vor jedem MMIO-Read erfolgen vier Root-BAR-Dummywrites von null an `0x130030`. Das betrifft auch die GMD-Probe. Ein als reines, schreibfreies MMIO-Lesen beschriebener Pfad wäre hier unvollständig; das bisherige Read-only-BAR-Mapping wurde ersetzt. Ohne beide Opt-ins erfolgen weiterhin keine MMIO-Zugriffe. Es gibt keine PCI-Command-/D0-, Busmaster-, GGTT-, PAT-, WOPCM-, Firmware- oder Engine-Programmierung.

Ein fehlgeschlagener Get kann bereits einen Request ausgelöst haben. Daher wird auch in diesem Fall ein Put versucht. Bei fehlgeschlagenem Put bleiben eigene Lease, BAR-Mapping, Provider-Open und PCI-/Servicereferenzen gehalten. Ein späterer administrativer Verbindungsaufbau oder Service-Stop versucht den begrenzten Abbau erneut. Erst ein bestätigter ACK-Clear erlaubt Map-Release, Close und Referenzfreigabe. Fehlende native Power-Transition-Synchronisierung bleibt ein Geräteprüfpunkt; PCI-Rechecks schließen einen Zustandswechsel unmittelbar danach nicht aus.

## Status, Installer und tatsächlicher Build

ABI 1 wird um **Selector 6 / 80 Byte** erweitert; bestehende Selector-Layouts bleiben erhalten. Exportiert werden Status, Get/Put-Abbau, Read-/Request-/Flushzählung, ACK, beobachtete IP-Versionen und gehaltene Ressourcen. Adressen werden nicht ausgegeben. `gpuExecuted=0` und `metalVerified=0` bleiben Pflicht. Ereignisse 50–53 unterscheiden Handshake, Fehler und Cleanup. Der Sammler liest die neue Ausgabe nur bei der aktivierten Driver-Eigenschaft und erhält Snapshot/Traces auch bei Fehlern.

Auf einem Mac-Buildhost:

```sh
python3 tools/build_native.py --sdk /path/to/MacKernelSDK --out build/native-probe --forcewake-probe --debug-log
```

Die native CI baut getrennte Diagnose- und Forcewake-Probe-Artefakte. Beide sind unsigniert; die Probevariante enthält den Opt-in bereits im `Info.plist`. Der Installerplan zeigt `forcewake_probe_enabled` und `lnl_read_flush_writes_enabled` an. Er aktiviert die Kext nur mit seinem vorhandenen ausdrücklichen `--enable`; eine kopierte Kext ist kein Ladetest. Das Abschalten von Firmware Secure Boot erlaubt keine automatische SIP-/AMFI-Änderung und bestätigt keine native Kext-Zulassung.

Nach einem tatsächlichen nativen Kext-Start:

```sh
sudo python3 tools/collect_macos.py --out ./arc130v-native-bericht
```

Ein erfolgreicher Handshake bestätigt ausschließlich Aufwecken und Freigabe des Main-GT. Als nächste echte GPU-Stufen fehlen ein serviceeigener GGTT-Allocator mit Scratch-/PAT-/MCR- und IOMMU-Lebenszyklus, authentifizierter GuC-Start, CT-/Scheduleranschluss, Shader-Dispatch und Ergebnis-/Fence-Nachweis. Erst danach kann die native Metal-/Display-Anbindung abgenommen werden. Ein zufällig leerer GGTT-Eintrag oder MMIO-Readback wird nicht als freier Adressraum beziehungsweise abgeschlossene TLB-Invalidation ausgegeben.

Quellenpin: Linux v6.17, `e5f0a698b34ed76002dc5cff3804a61c80233a7a`. Die [Forcewake-Implementierung](https://github.com/torvalds/linux/blob/e5f0a698b34ed76002dc5cff3804a61c80233a7a/drivers/gpu/drm/xe/xe_force_wake.c), [MMIO-Implementierung](https://github.com/torvalds/linux/blob/e5f0a698b34ed76002dc5cff3804a61c80233a7a/drivers/gpu/drm/xe/xe_mmio.c) und [Plattformregel](https://github.com/torvalds/linux/blob/e5f0a698b34ed76002dc5cff3804a61c80233a7a/drivers/gpu/drm/xe/xe_device_wa_oob.rules) sind per SHA-256 in der Referenzliste gebunden. Intel-MIT-Herkunft bleibt erhalten; eigener Code steht unter GPL-3.0-only.
