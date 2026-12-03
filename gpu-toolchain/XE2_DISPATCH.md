# Eigener Xe2-Kernel über LBSubmitCompute

`xe2_dispatch.py` baut den ganzen Client-Puffer, den Selector 11
(`LBSubmitCompute`, erste CCS, Standard) oder Selector 4 (`LBSubmit`, RCS) an
`0x1_0010_0000` in die gemeinsame PPGTT bindet und ab Byte 0 als nicht
privilegierten Batch startet:

| Offset | Inhalt |
| ---: | --- |
| `0x0000` | Batch (92 Dwords auf RCS, 90 auf CCS) |
| `0x1000` | ISA des eigenen Kernels (896 Byte, unverändert, keine Implicit-Args) |
| `0x2000` | indirekte Cross-Thread-Daten: Ausgabezeiger, `count`, Nullen bis 64 Byte |
| `0x3000` | 64 Eingabewerte |
| `0x4000` | 64 Ausgabewerte |
| `0x5000` | Marker des abschließenden PIPE_CONTROL, `+0x40` Post-Sync des Walkers |

Batchfolge: PIPE_CONTROL (CS-Stall, DC-Flush, Dataport-Flush, Texture-
Invalidate), nur auf RCS PIPELINE_SELECT GPGPU (der RCS startet in der
3D-Pipeline, die CCS kennt nur GPGPU),
STATE_COMPUTE_MODE, CFE_STATE, PIPE_CONTROL, STATE_BASE_ADDRESS, COMPUTE_WALKER,
PIPE_CONTROL mit Post-Sync, MI_BATCH_BUFFER_END.

Feldwerte aus intel/compute-runtime `7323fcaf` (MIT), wie der OpenCL-Pfad sie
für diesen Kernel setzt:

- Layouts: [hw_cmds_generated_xe2_hpg_core.inl](https://github.com/intel/compute-runtime/blob/7323fcafa8979708e73f1865c61cb9790b367948/shared/source/generated/xe2_hpg_core/hw_cmds_generated_xe2_hpg_core.inl).
- Reihenfolge SCM, CFE, SBA und PIPE_CONTROL vor SBA:
  [command_stream_receiver_hw_base.inl](https://github.com/intel/compute-runtime/blob/7323fcafa8979708e73f1865c61cb9790b367948/shared/source/command_stream/command_stream_receiver_hw_base.inl).
- STATE_COMPUTE_MODE (EU-Scheduling Round Robin, UAV-Kohärenz Dataport-L1):
  [command_encoder_xe2_hpg_core.cpp](https://github.com/intel/compute-runtime/blob/7323fcafa8979708e73f1865c61cb9790b367948/shared/source/xe2_hpg_core/command_encoder_xe2_hpg_core.cpp).
- CFE_STATE: [preamble_xehp_and_later.inl](https://github.com/intel/compute-runtime/blob/7323fcafa8979708e73f1865c61cb9790b367948/shared/source/helpers/preamble_xehp_and_later.inl).
- Xe2 hat keine Indirect-Object-Base; General State Base ist die Basis der
  indirekten Daten: [state_base_address_xehp_and_later.inl](https://github.com/intel/compute-runtime/blob/7323fcafa8979708e73f1865c61cb9790b367948/shared/source/helpers/state_base_address_xehp_and_later.inl).
  MOCS bleibt 0, weil Xe2 MOCS an den PAT-Index der PTE abgibt.
- COMPUTE_WALKER: [command_encoder_xehp_and_later.inl](https://github.com/intel/compute-runtime/blob/7323fcafa8979708e73f1865c61cb9790b367948/shared/source/command_container/command_encoder_xehp_and_later.inl).
  SIMT32, Hardware-Local-IDs (ein Kanal, Gruppe 32: keine Laufzeit-IDs),
  deshalb Kernelstart = ISA + 128 (`offset_to_skip_per_thread_data_load`),
  Inline-Parameter (erste 32 Cross-Thread-Bytes), indirekte Länge 64,
  ein Thread pro Gruppe mit TG_SIZE_1, Thread-Preemption aus
  (`disable_mid_thread_preemption`), zwei Gruppen für 64 Elemente.

Offen und nur auf der Hardware zu klären: compute-runtime nutzt auf Xe2 nur
CCS, nie RCS, deshalb ist CCS der Standard und der RCS-Weg (PIPELINE_SELECT aus
Mesas `xe2.xml`) nur der Vergleich; die EU-Zahl für
`MaximumNumberOfThreads` ist mit 56 angenommen; ob STATE_SIP nötig ist, wenn
der Kernel Thread-Preemption abschaltet.

```bash
sudo python3 tools/collect_macos.py --out bericht --guc-firmware lnl_guc_70.bin --compute-test
sudo python3 tools/collect_macos.py --out bericht --guc-firmware lnl_guc_70.bin --compute-test rcs
```

`compute_test.gpu_kernel_executed` ist nur wahr, wenn der Selector Erfolg meldet
und alle 64 Ausgaben der CPU-Referenz gleichen. Die Referenz stimmt Wert für
Wert mit `fixtures/own-kernel-results.bin` aus dem Windows-Lauf überein.

Ohne Python-IOKit geht derselbe Lauf mit dem nativen `lbrun` aus dem
Installer-Archiv (`bin/lbrun`, Quelle `userspace/`):

```bash
python3 gpu-toolchain/xe2_dispatch.py --image kernel.bin
```

```bash
sudo bin/lbrun --guc lnl_guc_70.bin kernel.bin result.bin
```

```bash
python3 gpu-toolchain/xe2_dispatch.py --check result.bin
```

`--engine rcs` (und `--rcs` beim Bild) nimmt die Render-Queue. `--guc` ist nur
beim ersten Lauf nach dem Laden nötig; danach meldet der Treiber, dass der
Bring-up schon gelaufen ist, und `lbrun` reicht nur den Batch ein.
