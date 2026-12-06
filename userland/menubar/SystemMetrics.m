// SPDX-License-Identifier: BSD-2-Clause-Patent
// System metrics collector for ErhaiStatus.
// Closed-menu sampling calls only host_processor_info and host_statistics64.
// Frequency domains, governor mode, load average, swap, and memory pressure are
// queried only while the menu is open; battery telemetry is read only from
// IOPowerSources callbacks and on menu open.
#import "SystemMetrics.h"
#include <IOKit/IOKitLib.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <mach/mach.h>
#include <mach/mach_host.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>

static BOOL readSysctlU64(const char *name, uint64_t *out) {
    size_t sz = sizeof(*out);
    return sysctlbyname(name, out, &sz, NULL, 0) == 0 && sz == sizeof(*out);
}

static BOOL readSysctlInt(const char *name, int *out) {
    size_t sz = sizeof(*out);
    return sysctlbyname(name, out, &sz, NULL, 0) == 0 && sz == sizeof(*out);
}

static BOOL cfReadInt64(CFDictionaryRef dict, CFStringRef key, int64_t *out) {
    if (!dict) return NO;
    CFTypeRef v = CFDictionaryGetValue(dict, key);
    if (!v || CFGetTypeID(v) != CFNumberGetTypeID()) return NO;
    return CFNumberGetValue((CFNumberRef)v, kCFNumberSInt64Type, out) ? YES : NO;
}

static BOOL cfReadBool(CFTypeRef v, BOOL *out) {
    if (!v) return NO;
    if (CFGetTypeID(v) == CFBooleanGetTypeID()) {
        *out = CFBooleanGetValue((CFBooleanRef)v) ? YES : NO;
        return YES;
    }
    if (CFGetTypeID(v) == CFNumberGetTypeID()) {
        int64_t n = 0;
        if (CFNumberGetValue((CFNumberRef)v, kCFNumberSInt64Type, &n)) {
            *out = n != 0;
            return YES;
        }
    }
    return NO;
}

static BOOL regReadInt64(io_service_t svc, CFStringRef key, int64_t *out) {
    CFTypeRef v = IORegistryEntryCreateCFProperty(svc, key, kCFAllocatorDefault, 0);
    if (!v) return NO;
    BOOL ok = NO;
    if (CFGetTypeID(v) == CFNumberGetTypeID()) {
        ok = CFNumberGetValue((CFNumberRef)v, kCFNumberSInt64Type, out) ? YES : NO;
    }
    CFRelease(v);
    return ok;
}

static BOOL regReadBool(io_service_t svc, CFStringRef key, BOOL *out) {
    CFTypeRef v = IORegistryEntryCreateCFProperty(svc, key, kCFAllocatorDefault, 0);
    if (!v) return NO;
    BOOL ok = cfReadBool(v, out);
    CFRelease(v);
    return ok;
}

static int64_t signExtend32IfNeeded(int64_t v) {
    // 32-bit OSNumber signed values may arrive zero-extended in [2^31, 2^32 - 1].
    if (v > (int64_t)INT32_MAX && v <= (int64_t)UINT32_MAX) {
        return (int64_t)(int32_t)(uint32_t)v;
    }
    return v;
}

@implementation ErhaiMetricsCollector {
    host_t _host;
    vm_size_t _pageSize;
    uint64_t _totalMemBytes;

    BOOL _havePrevCpu;
    uint64_t _prevUser;
    uint64_t _prevNice;
    uint64_t _prevSys;
    uint64_t _prevIdle;

    unsigned _perfLevelCount;
    unsigned _perfLevelCores[kErhaiMaxClusters];
    unsigned _totalPhysicalCores;

    // Looked up once: both services live as long as the system.
    io_service_t _battery;
    io_service_t _thermal;
}

- (instancetype)init {
    self = [super init];
    if (!self) return nil;
    _host = mach_host_self();
    _pageSize = 4096;
    (void)host_page_size(_host, &_pageSize);
    (void)readSysctlU64("hw.memsize", &_totalMemBytes);
    _battery = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleSmartBattery"));
    _thermal = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoThermal"));

    int total = 0;
    if (readSysctlInt("hw.physicalcpu", &total) && total > 0) {
        _totalPhysicalCores = (unsigned)total;
    }
    int levels = 0;
    if (readSysctlInt("hw.nperflevels", &levels) && levels > 0) {
        if (levels > kErhaiMaxClusters) levels = kErhaiMaxClusters;
        for (int i = 0; i < levels; ++i) {
            char key[64];
            snprintf(key, sizeof(key), "hw.perflevel%d.physicalcpu", i);
            int cores = 0;
            if (readSysctlInt(key, &cores) && cores > 0) {
                _perfLevelCores[_perfLevelCount++] = (unsigned)cores;
            }
        }
    }
    return self;
}

- (ErhaiCpuSample)sampleCpu {
    ErhaiCpuSample out = {0};
    natural_t cpuCount = 0;
    processor_info_array_t cpuInfo = NULL;
    mach_msg_type_number_t numCpuInfo = 0;
    kern_return_t kr = host_processor_info(_host, PROCESSOR_CPU_LOAD_INFO, &cpuCount, &cpuInfo, &numCpuInfo);
    if (kr != KERN_SUCCESS || !cpuInfo || cpuCount == 0) return out;

    uint64_t user = 0, nice = 0, sys = 0, idle = 0;
    for (natural_t i = 0; i < cpuCount; ++i) {
        const integer_t *ticks = &cpuInfo[(size_t)i * CPU_STATE_MAX];
        user += (uint32_t)ticks[CPU_STATE_USER];
        nice += (uint32_t)ticks[CPU_STATE_NICE];
        sys  += (uint32_t)ticks[CPU_STATE_SYSTEM];
        idle += (uint32_t)ticks[CPU_STATE_IDLE];
    }
    vm_deallocate(mach_task_self(), (vm_address_t)cpuInfo, (vm_size_t)numCpuInfo * sizeof(integer_t));

    if (_havePrevCpu) {
        uint64_t dUser = (user - _prevUser) + (nice - _prevNice);
        uint64_t dSys  = sys - _prevSys;
        uint64_t dIdle = idle - _prevIdle;
        uint64_t dTot  = dUser + dSys + dIdle;
        if (dTot > 0) {
            out.userPercent   = 100.0 * (double)dUser / (double)dTot;
            out.systemPercent = 100.0 * (double)dSys / (double)dTot;
            out.totalPercent  = 100.0 * (double)(dUser + dSys) / (double)dTot;
            out.valid = YES;
        }
    }
    _prevUser = user;
    _prevNice = nice;
    _prevSys  = sys;
    _prevIdle = idle;
    _havePrevCpu = YES;
    return out;
}

- (ErhaiMemSample)sampleMemory {
    ErhaiMemSample out = {0};
    out.totalBytes = _totalMemBytes;
    vm_statistics64_data_t vm = {0};
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    kern_return_t kr = host_statistics64(_host, HOST_VM_INFO64, (host_info64_t)&vm, &count);
    if (kr != KERN_SUCCESS) return out;

    uint64_t appPages = vm.internal_page_count > vm.purgeable_count
        ? (vm.internal_page_count - vm.purgeable_count) : 0;
    uint64_t wiredPages = vm.wire_count;
    uint64_t compPages = vm.compressor_page_count;

    out.compressedBytes = compPages * (uint64_t)_pageSize;
    out.usedBytes = (appPages + wiredPages + compPages) * (uint64_t)_pageSize;
    if (out.totalBytes > 0) {
        double pct = 100.0 * (double)out.usedBytes / (double)out.totalBytes;
        if (pct < 0.0) pct = 0.0;
        if (pct > 100.0) pct = 100.0;
        out.usedPercent = pct;
    }
    out.valid = YES;
    return out;
}

- (ErhaiMenuDetails)sampleMenuDetails {
    ErhaiMenuDetails out = {0};

    // CPU frequency domains from PianoThermal.
    io_service_t thermal = _thermal;
    if (thermal) {
        for (unsigned d = 0; d < kErhaiMaxClusters; ++d) {
            char curKey[32], maxKey[32];
            snprintf(curKey, sizeof(curKey), "cpu%u-current-khz", d);
            snprintf(maxKey, sizeof(maxKey), "cpu%u-max-khz", d);
            CFStringRef cfCur = CFStringCreateWithCString(kCFAllocatorDefault, curKey, kCFStringEncodingUTF8);
            CFStringRef cfMax = CFStringCreateWithCString(kCFAllocatorDefault, maxKey, kCFStringEncodingUTF8);
            int64_t cur = 0, mx = 0;
            BOOL hasCur = cfCur && regReadInt64(thermal, cfCur, &cur);
            BOOL hasMax = cfMax && regReadInt64(thermal, cfMax, &mx);
            if (cfCur) CFRelease(cfCur);
            if (cfMax) CFRelease(cfMax);
            if (hasCur || hasMax) {
                ErhaiClusterInfo *c = &out.clusters[out.clusterCount++];
                c->currentKhz = hasCur && cur > 0 ? (uint32_t)cur : 0;
                c->maxKhz = hasMax && mx > 0 ? (uint32_t)mx : 0;
                c->valid = hasCur && cur > 0;
            }
        }
    }

    // Match hw.perflevelN core counts (ordered fastest first by XNU) to SCMI domains by max frequency.
    if (out.clusterCount > 0) {
        if (_perfLevelCount == out.clusterCount) {
            unsigned order[kErhaiMaxClusters];
            for (unsigned i = 0; i < out.clusterCount; ++i) order[i] = i;
            // Sort domain indices descending by maxKhz so index 0 matches perflevel0 (Performance).
            for (unsigned i = 0; i < out.clusterCount; ++i) {
                for (unsigned j = i + 1; j < out.clusterCount; ++j) {
                    if (out.clusters[order[j]].maxKhz > out.clusters[order[i]].maxKhz) {
                        unsigned tmp = order[i];
                        order[i] = order[j];
                        order[j] = tmp;
                    }
                }
            }
            for (unsigned p = 0; p < _perfLevelCount; ++p) {
                out.clusters[order[p]].cores = _perfLevelCores[p];
            }
        } else if (out.clusterCount == 1 && _totalPhysicalCores > 0) {
            out.clusters[0].cores = _totalPhysicalCores;
        }
    }

    int mode = 0;
    if (readSysctlInt("kern.erhai_cpu.mode", &mode)) {
        out.cpuModeValid = YES;
        out.cpuMode = mode;
    }

    double loads[3] = {0};
    if (getloadavg(loads, 3) >= 1) {
        out.loadValid = YES;
        out.load1m = loads[0];
    }

    struct xsw_usage xsw = {0};
    size_t xswSize = sizeof(xsw);
    if (sysctlbyname("vm.swapusage", &xsw, &xswSize, NULL, 0) == 0 && xswSize >= sizeof(xsw)) {
        out.swapValid = YES;
        out.swapUsedBytes = xsw.xsu_used;
    }

    int pressure = 0;
    if (readSysctlInt("kern.memorystatus_vm_pressure_level", &pressure)) {
        out.pressureValid = YES;
        out.pressureLevel = pressure;
    }

    return out;
}

- (ErhaiPowerSample)readPowerFull:(BOOL)full {
    ErhaiPowerSample out = {0};
    out.timeToFullMin = 65535;
    out.timeToEmptyMin = 65535;

    io_service_t batt = _battery;
    if (!batt) return out;

    BOOL rawExt = NO, ext = NO;
    BOOL hasRawExt = regReadBool(batt, CFSTR("AppleRawExternalConnected"), &rawExt);
    BOOL hasExt = regReadBool(batt, CFSTR(kIOPMPSExternalConnectedKey), &ext);
    out.externalConnected = hasExt ? ext : rawExt;
    out.online = hasRawExt ? rawExt : ext;

    CFTypeRef telRef = IORegistryEntryCreateCFProperty(batt, CFSTR("PowerTelemetryData"), kCFAllocatorDefault, 0);
    if (telRef && CFGetTypeID(telRef) == CFDictionaryGetTypeID()) {
        CFDictionaryRef tel = (CFDictionaryRef)telRef;
        int64_t vin = 0, iin = 0, pin = 0, pbatt = 0, load = 0;
        BOOL hasPin = cfReadInt64(tel, CFSTR("SystemPowerIn"), &pin);
        BOOL hasBatt = cfReadInt64(tel, CFSTR("BatteryPower"), &pbatt);
        BOOL hasLoad = cfReadInt64(tel, CFSTR("SystemLoad"), &load);
        if (cfReadInt64(tel, CFSTR("SystemVoltageIn"), &vin) && vin > 0) out.systemVoltageInMv = (uint32_t)vin;
        if (cfReadInt64(tel, CFSTR("SystemCurrentIn"), &iin) && iin > 0) out.systemCurrentInMa = (uint32_t)iin;
        if (hasPin && pin > 0) out.systemPowerInMw = (uint64_t)pin;
        if (hasBatt) out.batteryPowerMw = pbatt;
        if (hasLoad && load > 0) out.systemLoadMw = (uint64_t)load;
        out.telemetryValid = hasPin || hasBatt || hasLoad;
    }
    if (telRef) CFRelease(telRef);

    out.valid = hasRawExt || hasExt || out.telemetryValid;

    if (full) {
        int64_t curCap = 0, maxCap = 100, volt = 0, amp = 0, temp = 0, ttf = 65535, tte = 65535;
        if (regReadInt64(batt, CFSTR(kIOPMPSCurrentCapacityKey), &curCap)) {
            if (regReadInt64(batt, CFSTR(kIOPMPSMaxCapacityKey), &maxCap) && maxCap > 0 && maxCap != 100) {
                out.percent = (int)((curCap * 100 + maxCap / 2) / maxCap);
            } else {
                out.percent = (int)curCap;
            }
            if (out.percent < 0) out.percent = 0;
            if (out.percent > 100) out.percent = 100;
            out.valid = YES;
        }
        (void)regReadBool(batt, CFSTR(kIOPMPSIsChargingKey), &out.charging);
        (void)regReadBool(batt, CFSTR("FullyCharged"), &out.fullyCharged);
        if (regReadInt64(batt, CFSTR(kIOPMPSVoltageKey), &volt) && volt > 0) {
            out.voltageMv = (int)volt;
        }
        if (regReadInt64(batt, CFSTR("InstantAmperage"), &amp) ||
            regReadInt64(batt, CFSTR(kIOPMPSAmperageKey), &amp)) {
            out.amperageMa = (int)signExtend32IfNeeded(amp);
        }
        if (regReadInt64(batt, CFSTR("Temperature"), &temp)) {
            out.temperatureC = (double)signExtend32IfNeeded(temp) / 100.0;
            if (out.temperatureC > -40.0 && out.temperatureC < 120.0) {
                out.temperatureValid = YES;
            }
        }
        if (regReadInt64(batt, CFSTR("AvgTimeToFull"), &ttf) && ttf > 0 && ttf < 65535) {
            out.timeToFullMin = (unsigned)ttf;
        }
        if (regReadInt64(batt, CFSTR("AvgTimeToEmpty"), &tte) && tte > 0 && tte < 65535) {
            out.timeToEmptyMin = (unsigned)tte;
        }
        CFTypeRef adRef = IORegistryEntryCreateCFProperty(batt, CFSTR(kIOPMPSAdapterDetailsKey), kCFAllocatorDefault, 0);
        if (adRef && CFGetTypeID(adRef) == CFDictionaryGetTypeID()) {
            CFDictionaryRef ad = (CFDictionaryRef)adRef;
            int64_t watts = 0;
            if (cfReadInt64(ad, CFSTR(kIOPMPSAdapterDetailsWattsKey), &watts) && watts > 0) {
                out.adapterWatts = (uint32_t)watts;
            }
            CFTypeRef descRef = CFDictionaryGetValue(ad, CFSTR(kIOPMPSAdapterDetailsDescriptionKey));
            if (descRef && CFGetTypeID(descRef) == CFStringGetTypeID()) {
                CFStringGetCString((CFStringRef)descRef, out.adapterDescription,
                                   sizeof(out.adapterDescription), kCFStringEncodingUTF8);
            }
        }
        if (adRef) CFRelease(adRef);
    }

    return out;
}

@end
