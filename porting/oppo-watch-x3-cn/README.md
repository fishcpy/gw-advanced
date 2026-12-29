# OPPO Watch X3 (`OWW261_11_A.318`) -> Galaxy Watch Ultra (`SM-L705F`) DSU Port

Reproducible Stage-2 EROFS DSU port of China domestic **OPPO Watch X3 (`OWW261_11_A.318`, project `25901`, ColorOS 17.0.0 Watch 8.0, Android 11 / SDK 30 / `armeabi-v7a`)** onto Samsung Galaxy Watch Ultra (`SM-L705F`, Exynos W1000 `s5e5535`, Android 16 vendor `202504`), carrying forward every `v0.4.2` hardware/HAL/health/UX fix from `porting/oppo-watch-x2-cn/`.

## Verified Differences Adapted for X3 (`OWW261_11_A.318`) vs X2 (`OWW251_11_A.319`)

| Area | X2 (`OWW251_11_A.319`) | X3 (`OWW261_11_A.318`) | Adaptation Applied |
|---|---|---|---|
| Project / Identity Props | `OWW251` / `24908` / `24908,10,17.0.0;24912,10,17.0.0` | `OWW261` / `25901` / `XL901` / `25901,6,17.0.0` | Verbatim `/system/build_25901.prop` properties injected into `preadapt_config_a318.json` and `gw_oww261_port_a318.rc` |
| HeyTap Pairing Color SKU (`ro.hw.phone.color`) | `00000011` | `00202511` (verified in `HeySetupWizard` `OWW261` branch) | Updated to `00202511` so BLE FastPair & HeyTap Health recognize OPPO Watch X3 |
| Bluetooth Local Name (`libbluetooth_shim.c`) | Hardcoded `"OPPO Watch X2"` | `"OPPO Watch X3 XXXX"` | Dynamic `ro.product.model`/`ro.product.marketname` detection in shared `libbluetooth_shim.c` |
| NFC JNI (`NfcNci.apk` / `nfc_nci_jni_bridge.cpp`) | 139 native methods | **140 native methods** (`NativeNfcMposManager.doNotifyEEReaderEvent(I)V` added) + `NativeT4tNfceeManager` / `NativeExtFieldDetectManager` | Added `doNotifyEEReaderEvent`, fixed exact manager class names, and added per-method fallback registration for optional classes |
| Default Notification Tone | `OnTheHunt.ogg` | `Simple.ogg` (verified in X3 `vendor/build.prop`) | Updated `ro.config.notification_sound=Simple.ogg` |
| ECG (`HeyEcg` + `libecgprocess.so`) | `devicesHwVersion=5` -> `WatchVersion=65` | `devicesHwVersion=6` -> `WatchVersion=105` | Disassembly verified `0x5404..0x5410`: BOTH `65` and `105` use identical `0.21457672119 * 1.05` (`4438.417 counts/mV`), `size=2` @ 250 Hz, sensor type `69812` |
| Binary Patchers | `libstagefright.so`, `libsensorservice.so`, `libcodec2_soft_avcdec.so`, `init` | Same Android 11 ARM32 builds | All 4 patchers verified `[PASS]` directly on real `OWW261_11_A.318` donor binaries (`0xa73cc`/`0xa7b10`, `0x1ef4e`, `0x1f58c`, `init`) |
| Reserve APKs & JNI `.so` | 57 dirs (19 JNI apps) | 55 dirs (19 JNI apps incl. `LiCarWatch`, `HeyHeartRateBroadcast`) | `build_dsu_bundle_a318.sh` dynamically extracts all `lib/armeabi-v7a/*.so` across all `/system/reserve/*/*.apk` |

## Build

```bash
./porting/oppo-watch-x3-cn/build_dsu_bundle_a318.sh \
  --oww-zip        /path/to/OWW261_11_OTA_3180_all_202610191219.zip \
  --vendor-selinux /path/to/l705f/vendor/etc/selinux \
  --odm-selinux    /path/to/l705f/odm/etc/selinux \
  --out-dir        /path/to/dsu_out_oww261_a318_v0.4.2
```

(Or pass `--oww-parts /path/to/extracted/parts` containing `system.img`, `system_ext.img`, `product.img`.)
