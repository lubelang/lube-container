/*
 * vz_darwin.m - Native Apple Virtualization.framework Engine & Display View for Lube Container
 *
 * Implements hardware-accelerated VMs (Windows 11 ARM64 + EFI payloads) on macOS:
 *   - VZGenericPlatformConfiguration + persisted VZGenericMachineIdentifier
 *   - VZEFIBootLoader + persisted VZEFIVariableStore
 *   - VZNVMExpressControllerDeviceConfiguration (macOS 14+) + VirtioBlock data disks
 *   - VZXHCIControllerConfiguration + VZUSBMassStorageDeviceConfiguration (Windows ISO + Provisioning ISO)
 *   - VZUSBKeyboardConfiguration + VZUSBScreenCoordinatePointingDeviceConfiguration
 *   - VZVirtioGraphicsDeviceConfiguration + native Cocoa VZVirtualMachineView Display Window
 *   - VZVirtioSoundDeviceConfiguration + VZNATNetworkDeviceAttachment (sticky MAC)
 *   - VZVirtioFileSystemDeviceConfiguration (VirtioFS shared folders)
 *   - VZSpiceAgentPortAttachment (clipboard) + VZVirtioConsoleDeviceSerialPortConfiguration + VZVirtioSocketDeviceConfiguration
 */
#import <Cocoa/Cocoa.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <QuartzCore/QuartzCore.h>
#import <Virtualization/Virtualization.h>
#include <AvailabilityMacros.h>
#include <math.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "lcontainer_os.h"

#define MAX_VMS 16
#define SERIAL_RING_CAP (256 * 1024)

@interface LcVmSlot : NSObject <VZVirtualMachineDelegate, NSWindowDelegate>
@property (nonatomic, copy) NSString *cid;
@property (nonatomic, copy) NSString *name;
@property (nonatomic, copy) NSString *macAddr;
@property (nonatomic, copy) NSString *consoleLogPath;
@property (nonatomic, copy) NSString *lastError;
@property (nonatomic, strong) VZVirtualMachine *vm;
@property (nonatomic, strong) dispatch_queue_t vmQueue;
@property (nonatomic, strong) NSWindow *displayWin;
@property (nonatomic, strong) VZVirtualMachineView *vmView;
@property (nonatomic, strong) NSPipe *serialOutPipe;
@property (nonatomic, strong) NSPipe *serialInPipe;
@property (nonatomic, strong) NSFileHandle *logHandle;
@property (nonatomic, strong) NSMutableData *serialRing;
@property (nonatomic, strong) NSLock *slotLock;
@property (nonatomic, assign) double startedAt;
@property (nonatomic, assign) uint64_t serialBytes;
@property (nonatomic, assign) int cpus;
@property (nonatomic, assign) uint64_t memBytes;
@property (nonatomic, assign) int width;
@property (nonatomic, assign) int height;
@property (nonatomic, assign) BOOL hasDisplay;
@property (nonatomic, assign) BOOL displayVisible;
@property (nonatomic, assign) int cachedState;
@end

static NSMutableDictionary<NSString *, LcVmSlot *> *g_vms = nil;
static NSLock *g_vms_lock = nil;

static void ensure_vm_registry(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        g_vms = [[NSMutableDictionary alloc] init];
        g_vms_lock = [[NSLock alloc] init];
    });
}

static const char *state_label(int st) {
    switch (st) {
    case 0: return "stopped";
    case 1: return "starting";
    case 2: return "running";
    case 3: return "paused";
    case 4: return "stopping";
    case 5: return "error";
    default: return "stopped";
    }
}

@implementation LcVmSlot

- (instancetype)init {
    self = [super init];
    if (self) {
        _slotLock = [[NSLock alloc] init];
        _serialRing = [[NSMutableData alloc] init];
        _lastError = @"";
    }
    return self;
}

- (void)appendSerialData:(NSData *)data {
    if (!data || data.length == 0) return;
    [self.slotLock lock];
    self.serialBytes += (uint64_t)data.length;
    [self.serialRing appendData:data];
    if (self.serialRing.length > SERIAL_RING_CAP) {
        NSUInteger drop = self.serialRing.length - SERIAL_RING_CAP;
        [self.serialRing replaceBytesInRange:NSMakeRange(0, drop) withBytes:NULL length:0];
    }
    if (self.logHandle) {
        @try {
            [self.logHandle writeData:data];
        } @catch (NSException *ex) {
            (void)ex;
        }
    }
    [self.slotLock unlock];
}

- (void)cleanupIO {
    if (self.serialOutPipe) {
        self.serialOutPipe.fileHandleForReading.readabilityHandler = nil;
    }
    if (self.logHandle) {
        @try { [self.logHandle closeFile]; } @catch (NSException *ex) { (void)ex; }
        self.logHandle = nil;
    }
}

- (void)closeDisplayOnMain {
    void (^work)(void) = ^{
        if (self.vmView) {
            self.vmView.virtualMachine = nil;
            self.vmView = nil;
        }
        if (self.displayWin) {
            self.displayWin.delegate = nil;
            [self.displayWin close];
            self.displayWin = nil;
        }
        self.displayVisible = NO;
    };
    if ([NSThread isMainThread]) work();
    else dispatch_sync(dispatch_get_main_queue(), work);
}

- (void)closeDisplayAsyncIfStopped {
    LcVmSlot *slot = self;
    dispatch_async(dispatch_get_main_queue(), ^{
        if (slot.cachedState == 0 || slot.cachedState == 5) {
            [slot closeDisplayOnMain];
        }
    });
}

- (void)guestDidStopVirtualMachine:(VZVirtualMachine *)virtualMachine {
    (void)virtualMachine;
    self.cachedState = 0;
    [self cleanupIO];
    [self closeDisplayAsyncIfStopped];
}

- (void)virtualMachine:(VZVirtualMachine *)virtualMachine didStopWithError:(NSError *)error {
    (void)virtualMachine;
    self.cachedState = error ? 5 : 0;
    if (error) self.lastError = [error localizedDescription] ?: @"VM stopped with error";
    [self cleanupIO];
    [self closeDisplayAsyncIfStopped];
}

- (BOOL)windowShouldClose:(NSWindow *)sender {
    (void)sender;
    self.displayVisible = NO;
    [sender orderOut:nil];
    return NO;
}

@end

static BOOL wait_sem_pumped(dispatch_semaphore_t sem, double timeout_sec) {
    CFAbsoluteTime deadline = CFAbsoluteTimeGetCurrent() + timeout_sec;
    while (CFAbsoluteTimeGetCurrent() < deadline) {
        if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 15 * NSEC_PER_MSEC)) == 0) {
            return YES;
        }
        if ([NSThread isMainThread]) {
            @autoreleasepool {
                [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
                                         beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
            }
        }
    }
    return NO;
}

static void copy_err(char *buf, size_t cap, NSString *msg) {
    if (!buf || cap == 0) return;
    if (!msg) { buf[0] = '\0'; return; }
    snprintf(buf, cap, "%s", [msg UTF8String] ?: "");
}

void vz_darwin_caps(LcVzCaps *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    @autoreleasepool {
        if (@available(macOS 13.0, *)) {
            out->supported = [VZVirtualMachine isSupported] ? 1 : 0;
            out->min_cpus = (int)[VZVirtualMachineConfiguration minimumAllowedCPUCount];
            out->max_cpus = (int)[VZVirtualMachineConfiguration maximumAllowedCPUCount];
            out->min_mem_bytes = [VZVirtualMachineConfiguration minimumAllowedMemorySize];
            out->max_mem_bytes = [VZVirtualMachineConfiguration maximumAllowedMemorySize];
            if (@available(macOS 15.0, *)) {
                out->nested_virt_supported = [VZGenericPlatformConfiguration isNestedVirtualizationSupported] ? 1 : 0;
            }
            snprintf(out->backend, sizeof(out->backend), "apple-virtualization");
        } else {
            out->supported = 0;
            snprintf(out->backend, sizeof(out->backend), "unsupported-macos-lt-13");
        }
    }
}

static LcVmSlot *lookup_slot(const char *id) {
    if (!id || !id[0]) return nil;
    ensure_vm_registry();
    NSString *key = [NSString stringWithUTF8String:id];
    [g_vms_lock lock];
    LcVmSlot *slot = g_vms[key];
    [g_vms_lock unlock];
    return slot;
}

static void open_or_focus_display_on_main(LcVmSlot *slot, NSString *title) {
    void (^work)(void) = ^{
        if (!slot || !slot.vm || !slot.hasDisplay) return;
        [NSApplication sharedApplication];
        if (!slot.displayWin) {
            CGFloat w = slot.width > 640 ? (CGFloat)slot.width : 1280.0;
            CGFloat h = slot.height > 400 ? (CGFloat)slot.height : 800.0;
            CGFloat view_w = fmin(w, 1280.0);
            CGFloat view_h = floor(view_w * (h / w));
            NSRect rect = NSMakeRect(0, 0, view_w, view_h);
            NSUInteger style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                               NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable;
            NSWindow *win = [[NSWindow alloc] initWithContentRect:rect
                                                        styleMask:style
                                                          backing:NSBackingStoreBuffered
                                                            defer:NO];
            [win setReleasedWhenClosed:NO];
            [win setTitle:(title && title.length > 0) ? title : [NSString stringWithFormat:@"Lube Container — %@", slot.name]];
            win.delegate = slot;

            VZVirtualMachineView *vv = [[VZVirtualMachineView alloc] initWithFrame:rect];
            vv.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
            vv.capturesSystemKeys = YES;
            if (@available(macOS 14.0, *)) {
                vv.automaticallyReconfiguresDisplay = YES;
            }
            vv.virtualMachine = slot.vm;
            [win setContentView:vv];
            [win center];
            slot.vmView = vv;
            slot.displayWin = win;
        }
        [slot.displayWin makeKeyAndOrderFront:nil];
        [NSApp activateIgnoringOtherApps:YES];
        if (slot.vmView) [slot.displayWin makeFirstResponder:slot.vmView];
        slot.displayVisible = YES;
    };
    if ([NSThread isMainThread]) work();
    else dispatch_sync(dispatch_get_main_queue(), work);
}

int vz_darwin_start(const LcVzStartCfg *cfg, char *err_buf, size_t err_cap) {
    if (err_buf && err_cap) err_buf[0] = '\0';
    if (!cfg || !cfg->id || !cfg->id[0]) {
        copy_err(err_buf, err_cap, @"Invalid VM id");
        return -1;
    }
    ensure_vm_registry();
    @autoreleasepool {
        if (@available(macOS 13.0, *)) {
            if (![VZVirtualMachine isSupported]) {
                copy_err(err_buf, err_cap, @"Apple Virtualization.framework is not supported on this host");
                return -1;
            }
            NSString *cid = [NSString stringWithUTF8String:cfg->id];
            LcVmSlot *existing = lookup_slot(cfg->id);
            if (existing && existing.vm && existing.cachedState != 0 && existing.cachedState != 5) {
                if (cfg->show_display && existing.hasDisplay) {
                    open_or_focus_display_on_main(existing, nil);
                }
                return 0;
            }
            if (existing) {
                [existing closeDisplayOnMain];
                [existing cleanupIO];
            }

            NSError *err = nil;
            VZVirtualMachineConfiguration *vmCfg = [[VZVirtualMachineConfiguration alloc] init];

            NSUInteger minC = [VZVirtualMachineConfiguration minimumAllowedCPUCount];
            NSUInteger maxC = [VZVirtualMachineConfiguration maximumAllowedCPUCount];
            NSUInteger reqC = (NSUInteger)(cfg->cpus > 0 ? cfg->cpus : 4);
            if (reqC < minC) reqC = minC;
            if (reqC > maxC) reqC = maxC;
            vmCfg.CPUCount = reqC;

            uint64_t minM = [VZVirtualMachineConfiguration minimumAllowedMemorySize];
            uint64_t maxM = [VZVirtualMachineConfiguration maximumAllowedMemorySize];
            uint64_t reqM = cfg->mem_bytes > 0 ? cfg->mem_bytes : (4ULL * 1024ULL * 1024ULL * 1024ULL);
            if (reqM < minM) reqM = minM;
            if (reqM > maxM) reqM = maxM;
            vmCfg.memorySize = reqM;

            /* Generic Platform + persistent MachineIdentifier */
            VZGenericPlatformConfiguration *plat = [[VZGenericPlatformConfiguration alloc] init];
            if (cfg->machine_id_path && cfg->machine_id_path[0]) {
                NSString *midPath = [NSString stringWithUTF8String:cfg->machine_id_path];
                NSData *midData = [NSData dataWithContentsOfFile:midPath];
                VZGenericMachineIdentifier *mid = midData ? [[VZGenericMachineIdentifier alloc] initWithDataRepresentation:midData] : nil;
                if (!mid) {
                    mid = [[VZGenericMachineIdentifier alloc] init];
                    [mid.dataRepresentation writeToFile:midPath atomically:YES];
                }
                plat.machineIdentifier = mid;
            }
            if (@available(macOS 15.0, *)) {
                if (cfg->nested_virt && [VZGenericPlatformConfiguration isNestedVirtualizationSupported]) {
                    plat.nestedVirtualizationEnabled = YES;
                }
            }
            vmCfg.platform = plat;

            /* EFI BootLoader + persisted NVRAM */
            VZEFIBootLoader *efi = [[VZEFIBootLoader alloc] init];
            if (cfg->efivars_path && cfg->efivars_path[0]) {
                NSURL *nvUrl = [NSURL fileURLWithPath:[NSString stringWithUTF8String:cfg->efivars_path]];
                VZEFIVariableStore *vs = nil;
                if (access(cfg->efivars_path, F_OK) == 0) {
                    vs = [[VZEFIVariableStore alloc] initWithURL:nvUrl];
                } else {
                    vs = [[VZEFIVariableStore alloc] initCreatingVariableStoreAtURL:nvUrl
                                                                              options:VZEFIVariableStoreInitializationOptionAllowOverwrite
                                                                                error:&err];
                }
                if (!vs) {
                    copy_err(err_buf, err_cap, err ? [err localizedDescription] : @"Failed to initialize EFI variable store");
                    return -1;
                }
                efi.variableStore = vs;
            }
            vmCfg.bootLoader = efi;

            /* Storage devices: OS disk (NVMe for Windows inbox stornvme.sys on macOS 14+), extra disk, ISOs over USB XHCI */
            NSMutableArray<VZStorageDeviceConfiguration *> *storage = [NSMutableArray array];
            BOOL need_xhci = NO;

            if (cfg->disk_path && cfg->disk_path[0]) {
                NSURL *durl = [NSURL fileURLWithPath:[NSString stringWithUTF8String:cfg->disk_path]];
                VZDiskImageStorageDeviceAttachment *att =
                    [[VZDiskImageStorageDeviceAttachment alloc] initWithURL:durl
                                                                  readOnly:NO
                                                               cachingMode:VZDiskImageCachingModeCached
                                                       synchronizationMode:VZDiskImageSynchronizationModeFsync
                                                                     error:&err];
                if (!att) {
                    copy_err(err_buf, err_cap, err ? [err localizedDescription] : @"Failed to attach primary OS disk");
                    return -1;
                }
                if (@available(macOS 14.0, *)) {
                    [storage addObject:[[VZNVMExpressControllerDeviceConfiguration alloc] initWithAttachment:att]];
                } else {
                    [storage addObject:[[VZVirtioBlockDeviceConfiguration alloc] initWithAttachment:att]];
                }
            }

            if (cfg->data_disk_path && cfg->data_disk_path[0] && access(cfg->data_disk_path, R_OK) == 0) {
                NSURL *durl = [NSURL fileURLWithPath:[NSString stringWithUTF8String:cfg->data_disk_path]];
                VZDiskImageStorageDeviceAttachment *att =
                    [[VZDiskImageStorageDeviceAttachment alloc] initWithURL:durl readOnly:NO error:&err];
                if (!att) {
                    copy_err(err_buf, err_cap, err ? [err localizedDescription] : @"Failed to attach data disk");
                    return -1;
                }
                [storage addObject:[[VZVirtioBlockDeviceConfiguration alloc] initWithAttachment:att]];
            }

            if (cfg->iso_path && cfg->iso_path[0] && access(cfg->iso_path, R_OK) == 0) {
                NSURL *iurl = [NSURL fileURLWithPath:[NSString stringWithUTF8String:cfg->iso_path]];
                VZDiskImageStorageDeviceAttachment *iatt =
                    [[VZDiskImageStorageDeviceAttachment alloc] initWithURL:iurl readOnly:YES error:&err];
                if (!iatt) {
                    copy_err(err_buf, err_cap, err ? [err localizedDescription] : @"Failed to attach Windows ISO");
                    return -1;
                }
                [storage addObject:[[VZUSBMassStorageDeviceConfiguration alloc] initWithAttachment:iatt]];
                need_xhci = YES;
            }

            if (cfg->provision_iso_path && cfg->provision_iso_path[0] && access(cfg->provision_iso_path, R_OK) == 0) {
                NSURL *purl = [NSURL fileURLWithPath:[NSString stringWithUTF8String:cfg->provision_iso_path]];
                VZDiskImageStorageDeviceAttachment *patt =
                    [[VZDiskImageStorageDeviceAttachment alloc] initWithURL:purl readOnly:YES error:&err];
                if (!patt) {
                    copy_err(err_buf, err_cap, err ? [err localizedDescription] : @"Failed to attach provisioning ISO");
                    return -1;
                }
                [storage addObject:[[VZUSBMassStorageDeviceConfiguration alloc] initWithAttachment:patt]];
                need_xhci = YES;
            }
            vmCfg.storageDevices = storage;

            if (need_xhci) {
                vmCfg.usbControllers = @[[[VZXHCIControllerConfiguration alloc] init]];
            }

            /* Graphics & Input */
            BOOL has_gfx = cfg->graphics ? YES : NO;
            int gw = cfg->width > 320 ? cfg->width : 1920;
            int gh = cfg->height > 200 ? cfg->height : 1200;
            if (has_gfx) {
                VZVirtioGraphicsDeviceConfiguration *gfx = [[VZVirtioGraphicsDeviceConfiguration alloc] init];
                gfx.scanouts = @[[[VZVirtioGraphicsScanoutConfiguration alloc] initWithWidthInPixels:gw heightInPixels:gh]];
                vmCfg.graphicsDevices = @[gfx];

                if (@available(macOS 14.0, *)) {
                    vmCfg.keyboards = @[[[VZUSBKeyboardConfiguration alloc] init]];
                }
                vmCfg.pointingDevices = @[[[VZUSBScreenCoordinatePointingDeviceConfiguration alloc] init]];
            }

            /* Audio */
            if (cfg->audio) {
                VZVirtioSoundDeviceConfiguration *snd = [[VZVirtioSoundDeviceConfiguration alloc] init];
                VZVirtioSoundDeviceOutputStreamConfiguration *outStream = [[VZVirtioSoundDeviceOutputStreamConfiguration alloc] init];
                outStream.sink = [[VZHostAudioOutputStreamSink alloc] init];
                VZVirtioSoundDeviceInputStreamConfiguration *inStream = [[VZVirtioSoundDeviceInputStreamConfiguration alloc] init];
                inStream.source = [[VZHostAudioInputStreamSource alloc] init];
                snd.streams = @[outStream, inStream];
                vmCfg.audioDevices = @[snd];
            }

            /* Network (NAT + persistent MAC) */
            VZVirtioNetworkDeviceConfiguration *net = [[VZVirtioNetworkDeviceConfiguration alloc] init];
            net.attachment = [[VZNATNetworkDeviceAttachment alloc] init];
            NSString *resolvedMac = @"";
            if (cfg->mac_addr && cfg->mac_addr[0]) {
                VZMACAddress *m = [[VZMACAddress alloc] initWithString:[NSString stringWithUTF8String:cfg->mac_addr]];
                if (m) { net.MACAddress = m; resolvedMac = m.string; }
            }
            if (resolvedMac.length == 0) {
                VZMACAddress *m = [VZMACAddress randomLocallyAdministeredAddress];
                net.MACAddress = m;
                resolvedMac = m.string ?: @"";
            }
            vmCfg.networkDevices = @[net];

            /* VirtioFS Shared Folder */
            if (cfg->share_host_path && cfg->share_host_path[0] && access(cfg->share_host_path, R_OK) == 0) {
                NSString *tag = (cfg->share_tag && cfg->share_tag[0]) ? [NSString stringWithUTF8String:cfg->share_tag] : @"lube-share";
                NSURL *surl = [NSURL fileURLWithPath:[NSString stringWithUTF8String:cfg->share_host_path]];
                VZSharedDirectory *sdir = [[VZSharedDirectory alloc] initWithURL:surl readOnly:(cfg->share_readonly ? YES : NO)];
                VZVirtioFileSystemDeviceConfiguration *fsdev = [[VZVirtioFileSystemDeviceConfiguration alloc] initWithTag:tag];
                fsdev.share = [[VZSingleDirectoryShare alloc] initWithDirectory:sdir];
                vmCfg.directorySharingDevices = @[fsdev];
            }

            /* Spice Clipboard + Serial Port + Vsock + Entropy */
            if (cfg->spice_clipboard) {
                VZVirtioConsoleDeviceConfiguration *con = [[VZVirtioConsoleDeviceConfiguration alloc] init];
                VZVirtioConsolePortConfiguration *spPort = [[VZVirtioConsolePortConfiguration alloc] init];
                spPort.name = [VZSpiceAgentPortAttachment spiceAgentPortName];
                VZSpiceAgentPortAttachment *spAtt = [[VZSpiceAgentPortAttachment alloc] init];
                spAtt.sharesClipboard = YES;
                spPort.attachment = spAtt;
                con.ports[0] = spPort;
                vmCfg.consoleDevices = @[con];
            }

            NSPipe *outPipe = [NSPipe pipe];
            NSPipe *inPipe = [NSPipe pipe];
            VZVirtioConsoleDeviceSerialPortConfiguration *ser = [[VZVirtioConsoleDeviceSerialPortConfiguration alloc] init];
            ser.attachment = [[VZFileHandleSerialPortAttachment alloc]
                initWithFileHandleForReading:inPipe.fileHandleForReading
                        fileHandleForWriting:outPipe.fileHandleForWriting];
            vmCfg.serialPorts = @[ser];

            if (cfg->vsock) {
                vmCfg.socketDevices = @[[[VZVirtioSocketDeviceConfiguration alloc] init]];
            }
            vmCfg.entropyDevices = @[[[VZVirtioEntropyDeviceConfiguration alloc] init]];

            if (![vmCfg validateWithError:&err]) {
                copy_err(err_buf, err_cap, err ? [err localizedDescription] : @"VM configuration validation failed");
                return -1;
            }

            LcVmSlot *slot = [[LcVmSlot alloc] init];
            slot.cid = cid;
            slot.name = [NSString stringWithUTF8String:(cfg->name && cfg->name[0]) ? cfg->name : cfg->id];
            slot.macAddr = resolvedMac;
            slot.cpus = (int)reqC;
            slot.memBytes = reqM;
            slot.width = gw;
            slot.height = gh;
            slot.hasDisplay = has_gfx;
            slot.serialOutPipe = outPipe;
            slot.serialInPipe = inPipe;
            slot.cachedState = 1;
            slot.startedAt = CFAbsoluteTimeGetCurrent();

            if (cfg->console_log_path && cfg->console_log_path[0]) {
                NSString *lp = [NSString stringWithUTF8String:cfg->console_log_path];
                [[NSData data] writeToFile:lp atomically:YES];
                slot.consoleLogPath = lp;
                slot.logHandle = [NSFileHandle fileHandleForWritingAtPath:lp];
            }

            __weak LcVmSlot *wslot = slot;
            outPipe.fileHandleForReading.readabilityHandler = ^(NSFileHandle *fh) {
                NSData *chunk = [fh availableData];
                if (chunk.length > 0) [wslot appendSerialData:chunk];
            };

            dispatch_queue_t q = dispatch_queue_create("dev.lube.container.vm", DISPATCH_QUEUE_SERIAL);
            VZVirtualMachine *vm = [[VZVirtualMachine alloc] initWithConfiguration:vmCfg queue:q];
            vm.delegate = slot;
            slot.vm = vm;
            slot.vmQueue = q;

            [g_vms_lock lock];
            g_vms[cid] = slot;
            [g_vms_lock unlock];

            __block NSError *startErr = nil;
            dispatch_semaphore_t sem = dispatch_semaphore_create(0);
            dispatch_async(q, ^{
                [vm startWithCompletionHandler:^(NSError *se) {
                    startErr = se;
                    if (se) {
                        slot.cachedState = 5;
                        slot.lastError = [se localizedDescription] ?: @"Failed to start VM";
                    } else {
                        slot.cachedState = 2;
                    }
                    dispatch_semaphore_signal(sem);
                }];
            });
            if (!wait_sem_pumped(sem, 30.0)) {
                copy_err(err_buf, err_cap, @"Timed out starting Virtualization.framework VM");
                slot.cachedState = 5;
                return -1;
            }
            if (startErr) {
                slot.cachedState = 5;
                slot.lastError = [startErr localizedDescription] ?: @"Failed to start VM";
                copy_err(err_buf, err_cap, slot.lastError);
                [slot cleanupIO];
                return -1;
            }
            if (cfg->show_display && has_gfx && (slot.cachedState == 2 || slot.cachedState == 3)) {
                open_or_focus_display_on_main(slot, nil);
            }
            return 0;
        } else {
            copy_err(err_buf, err_cap, @"Apple Virtualization.framework requires macOS 13.0+");
            return -1;
        }
    }
}

static int vz_pause_or_resume(const char *id, BOOL is_resume, char *err_buf, size_t err_cap) {
    if (err_buf && err_cap) err_buf[0] = '\0';
    LcVmSlot *slot = lookup_slot(id);
    if (!slot || !slot.vm) {
        copy_err(err_buf, err_cap, is_resume ? @"VM cannot be resumed in its current state"
                                             : @"VM cannot be paused in its current state");
        return -1;
    }
    @autoreleasepool {
        __block NSError *opErr = nil;
        __block BOOL cannot = NO;
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        dispatch_queue_t q = slot.vmQueue ?: dispatch_get_main_queue();
        dispatch_async(q, ^{
            BOOL can = is_resume ? slot.vm.canResume : slot.vm.canPause;
            if (!can) {
                cannot = YES;
                dispatch_semaphore_signal(sem);
                return;
            }
            void (^done)(NSError *) = ^(NSError *e) {
                opErr = e;
                if (!e) slot.cachedState = is_resume ? 2 : 3;
                dispatch_semaphore_signal(sem);
            };
            if (is_resume) [slot.vm resumeWithCompletionHandler:done];
            else [slot.vm pauseWithCompletionHandler:done];
        });
        if (!wait_sem_pumped(sem, 10.0)) {
            copy_err(err_buf, err_cap, is_resume ? @"Timed out resuming VM" : @"Timed out pausing VM");
            return -1;
        }
        if (cannot) {
            copy_err(err_buf, err_cap, is_resume ? @"VM cannot be resumed in its current state"
                                                 : @"VM cannot be paused in its current state");
            return -1;
        }
        if (opErr) {
            copy_err(err_buf, err_cap, [opErr localizedDescription]);
            return -1;
        }
        return 0;
    }
}

int vz_darwin_stop(const char *id, int force, char *err_buf, size_t err_cap) {
    if (err_buf && err_cap) err_buf[0] = '\0';
    LcVmSlot *slot = lookup_slot(id);
    if (!slot || !slot.vm) return 0;
    @autoreleasepool {
        __block NSError *opErr = nil;
        __block BOOL didRequestAcpi = NO;
        __block BOOL didHardStop = NO;
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        dispatch_queue_t q = slot.vmQueue ?: dispatch_get_main_queue();
        dispatch_async(q, ^{
            if (!force && slot.vm.canRequestStop) {
                NSError *re = nil;
                [slot.vm requestStopWithError:&re];
                opErr = re;
                didRequestAcpi = (re == nil);
                dispatch_semaphore_signal(sem);
            } else if (slot.vm.canStop) {
                didHardStop = YES;
                [slot.vm stopWithCompletionHandler:^(NSError *se) {
                    opErr = se;
                    if (!se) {
                        slot.cachedState = 0;
                        [slot cleanupIO];
                    }
                    dispatch_semaphore_signal(sem);
                }];
            } else {
                slot.cachedState = 0;
                [slot cleanupIO];
                dispatch_semaphore_signal(sem);
            }
        });
        if (!wait_sem_pumped(sem, 10.0)) {
            copy_err(err_buf, err_cap, @"Timed out stopping VM");
            return -1;
        }
        if (opErr) {
            copy_err(err_buf, err_cap, [opErr localizedDescription]);
            return -1;
        }
        if (didHardStop || (!didRequestAcpi && slot.cachedState == 0)) {
            [slot closeDisplayOnMain];
        }
        return 0;
    }
}

int vz_darwin_pause(const char *id, char *err_buf, size_t err_cap) {
    return vz_pause_or_resume(id, NO, err_buf, err_cap);
}

int vz_darwin_resume(const char *id, char *err_buf, size_t err_cap) {
    return vz_pause_or_resume(id, YES, err_buf, err_cap);
}

static void fill_status(LcVmSlot *slot, LcVzStatus *out) {
    memset(out, 0, sizeof(*out));
    if (!slot || !slot.vm) return;
    out->found = 1;
    out->state = slot.cachedState;
    out->has_display = slot.hasDisplay ? 1 : 0;
    out->display_visible = slot.displayVisible ? 1 : 0;
    out->cpus = slot.cpus;
    out->mem_bytes = slot.memBytes;
    out->serial_bytes = slot.serialBytes;
    out->uptime_sec = (out->state == 2 || out->state == 3) ? (CFAbsoluteTimeGetCurrent() - slot.startedAt) : 0.0;
    snprintf(out->state_str, sizeof(out->state_str), "%s", state_label(out->state));
    snprintf(out->mac_addr, sizeof(out->mac_addr), "%s", [slot.macAddr UTF8String] ?: "");
    snprintf(out->last_error, sizeof(out->last_error), "%s", [slot.lastError UTF8String] ?: "");
}

int vz_darwin_status(const char *id, LcVzStatus *out) {
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    LcVmSlot *slot = lookup_slot(id);
    if (!slot) return 0;
    @autoreleasepool {
        fill_status(slot, out);
    }
    return 0;
}

int vz_darwin_list(char ids_out[][128], LcVzStatus stats_out[], int max_items) {
    ensure_vm_registry();
    int n = 0;
    @autoreleasepool {
        [g_vms_lock lock];
        NSArray *keys = [g_vms allKeys];
        for (NSString *k in keys) {
            if (n >= max_items) break;
            LcVmSlot *slot = g_vms[k];
            snprintf(ids_out[n], 128, "%s", [k UTF8String] ?: "");
            fill_status(slot, &stats_out[n]);
            n++;
        }
        [g_vms_lock unlock];
    }
    return n;
}

int vz_darwin_show_display(const char *id, const char *title, char *err_buf, size_t err_cap) {
    if (err_buf && err_cap) err_buf[0] = '\0';
    LcVmSlot *slot = lookup_slot(id);
    if (!slot || !slot.vm || !slot.hasDisplay) {
        copy_err(err_buf, err_cap, @"Running graphical VM not found");
        return -1;
    }
    @autoreleasepool {
        NSString *t = (title && title[0]) ? [NSString stringWithUTF8String:title] : nil;
        open_or_focus_display_on_main(slot, t);
    }
    return 0;
}

int vz_darwin_hide_display(const char *id) {
    LcVmSlot *slot = lookup_slot(id);
    if (!slot || !slot.displayWin) return 0;
    @autoreleasepool {
        void (^work)(void) = ^{
            if (slot.displayWin) [slot.displayWin orderOut:nil];
            slot.displayVisible = NO;
        };
        if ([NSThread isMainThread]) work();
        else dispatch_sync(dispatch_get_main_queue(), work);
    }
    return 0;
}

int vz_darwin_send_keys(const char *id, const char *combo, char *err_buf, size_t err_cap) {
    if (err_buf && err_cap) err_buf[0] = '\0';
    LcVmSlot *slot = lookup_slot(id);
    if (!slot || !slot.vm || !combo) {
        copy_err(err_buf, err_cap, @"VM not running");
        return -1;
    }
    @autoreleasepool {
        NSString *c = [[NSString stringWithUTF8String:combo] lowercaseString];
        void (^sendEv)(void) = ^{
            if (!slot.displayWin) open_or_focus_display_on_main(slot, nil);
            if (!slot.vmView) return;
            NSEventModifierFlags flags = 0;
            unsigned short keyCode = 0;
            NSString *chars = @"";
            if ([c isEqualToString:@"ctrl+alt+del"] || [c isEqualToString:@"cad"]) {
                flags = NSEventModifierFlagControl | NSEventModifierFlagOption;
                keyCode = 117; /* Forward Delete */
                chars = @"\x7F";
            } else if ([c isEqualToString:@"win+r"] || [c isEqualToString:@"cmd+r"]) {
                flags = NSEventModifierFlagCommand;
                keyCode = 15; /* R */
                chars = @"r";
            } else if ([c isEqualToString:@"win+e"]) {
                flags = NSEventModifierFlagCommand;
                keyCode = 14; /* E */
                chars = @"e";
            } else if ([c isEqualToString:@"win"]) {
                flags = NSEventModifierFlagCommand;
                keyCode = 55;
            } else if ([c isEqualToString:@"alt+f4"]) {
                flags = NSEventModifierFlagOption;
                keyCode = 118;
            } else if ([c isEqualToString:@"enter"]) {
                keyCode = 36;
                chars = @"\r";
            }
            NSInteger wn = slot.displayWin.windowNumber;
            NSEvent *dn = [NSEvent keyEventWithType:NSEventTypeKeyDown location:NSZeroPoint modifierFlags:flags
                                          timestamp:[[NSProcessInfo processInfo] systemUptime] windowNumber:wn
                                            context:nil characters:chars charactersIgnoringModifiers:chars isARepeat:NO keyCode:keyCode];
            NSEvent *up = [NSEvent keyEventWithType:NSEventTypeKeyUp location:NSZeroPoint modifierFlags:0
                                          timestamp:[[NSProcessInfo processInfo] systemUptime] windowNumber:wn
                                            context:nil characters:chars charactersIgnoringModifiers:chars isARepeat:NO keyCode:keyCode];
            [slot.vmView keyDown:dn];
            [slot.vmView keyUp:up];
        };
        if ([NSThread isMainThread]) sendEv();
        else dispatch_sync(dispatch_get_main_queue(), sendEv);
    }
    return 0;
}

static CALayer *lc_find_iosurface_layer(CALayer *layer) {
    if (!layer) return nil;
    if (layer.contents && CFGetTypeID((__bridge CFTypeRef)layer.contents) == IOSurfaceGetTypeID()) {
        return layer;
    }
    for (CALayer *child in layer.sublayers) {
        CALayer *found = lc_find_iosurface_layer(child);
        if (found) return found;
    }
    return nil;
}

static NSData *lc_encode_iosurface_png(CALayer *sl) {
    if (!sl || !sl.contents) return nil;
    IOSurfaceRef surf = (__bridge IOSurfaceRef)sl.contents;
    if (CFGetTypeID((CFTypeRef)surf) != IOSurfaceGetTypeID()) return nil;
    if (IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) return nil;
    size_t sw = IOSurfaceGetWidth(surf);
    size_t sh = IOSurfaceGetHeight(surf);
    size_t bpr = IOSurfaceGetBytesPerRow(surf);
    const uint8_t *base = (const uint8_t *)IOSurfaceGetBaseAddress(surf);
    if (!base || sw == 0 || sh == 0 || bpr < sw * 4) {
        IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
        return nil;
    }
    CGRect cr = sl.contentsRect;
    size_t x0 = (size_t)llround(fmax(0.0, cr.origin.x) * (double)sw);
    size_t y0 = (size_t)llround(fmax(0.0, cr.origin.y) * (double)sh);
    size_t cw = (size_t)llround(cr.size.width * (double)sw);
    size_t ch = (size_t)llround(cr.size.height * (double)sh);
    if (x0 >= sw) x0 = 0;
    if (y0 >= sh) y0 = 0;
    if (cw == 0 || x0 + cw > sw) cw = sw - x0;
    if (ch == 0 || y0 + ch > sh) ch = sh - y0;
    size_t rowBytes = cw * 4;
    NSMutableData *pxData = [NSMutableData dataWithLength:rowBytes * ch];
    uint8_t *dst = (uint8_t *)pxData.mutableBytes;
    for (size_t y = 0; y < ch; y++) {
        memcpy(dst + y * rowBytes, base + (y0 + y) * bpr + x0 * 4, rowBytes);
    }
    IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);

    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGDataProviderRef dp = CGDataProviderCreateWithCFData((__bridge CFDataRef)pxData);
    CGImageRef cgImg = (cs && dp) ? CGImageCreate(
        cw, ch, 8, 32, rowBytes, cs,
        kCGBitmapByteOrder32Little | kCGImageAlphaNoneSkipFirst,
        dp, NULL, false, kCGRenderingIntentDefault) : NULL;
    NSData *png = nil;
    if (cgImg) {
        NSBitmapImageRep *rep = [[NSBitmapImageRep alloc] initWithCGImage:cgImg];
        if (rep) png = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
        CGImageRelease(cgImg);
    }
    if (dp) CGDataProviderRelease(dp);
    if (cs) CGColorSpaceRelease(cs);
    return png;
}

int vz_darwin_screenshot(const char *id, const char *out_png, char *err_buf, size_t err_cap) {
    if (err_buf && err_cap) err_buf[0] = '\0';
    LcVmSlot *slot = lookup_slot(id);
    if (!slot || !slot.vm || !slot.hasDisplay || !out_png || !out_png[0]) {
        copy_err(err_buf, err_cap, @"Graphical VM or output path missing");
        return -1;
    }
    @autoreleasepool {
        __block BOOL ok = NO;
        NSString *path = [NSString stringWithUTF8String:out_png];
        void (^snap)(void) = ^{
            NSView *v = slot.vmView;
            if (!v || v.bounds.size.width < 10 || v.bounds.size.height < 10) {
                open_or_focus_display_on_main(slot, nil);
                v = slot.vmView;
                if (slot.displayWin) [slot.displayWin displayIfNeeded];
                [CATransaction flush];
                [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
                                         beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.15]];
            }
            if (!v) return;
            CALayer *sl = lc_find_iosurface_layer(v.layer);
            if (!sl) {
                for (NSView *sv in v.subviews) {
                    sl = lc_find_iosurface_layer(sv.layer);
                    if (sl) break;
                }
            }
            NSData *png = sl ? lc_encode_iosurface_png(sl) : nil;
            if (!png) {
                NSBitmapImageRep *rep = [v bitmapImageRepForCachingDisplayInRect:v.bounds];
                if (rep) {
                    [v cacheDisplayInRect:v.bounds toBitmapImageRep:rep];
                    png = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
                }
            }
            if (png) ok = [png writeToFile:path atomically:YES];
        };
        if ([NSThread isMainThread]) snap();
        else dispatch_sync(dispatch_get_main_queue(), snap);
        if (!ok) {
            copy_err(err_buf, err_cap, @"Failed to capture VM display framebuffer");
            return -1;
        }
    }
    return 0;
}

int vz_darwin_read_serial(const char *id, char *out_buf, size_t out_cap, size_t *out_len) {
    if (out_len) *out_len = 0;
    LcVmSlot *slot = lookup_slot(id);
    if (!slot) return -1;
    @autoreleasepool {
        [slot.slotLock lock];
        NSUInteger avail = slot.serialRing.length;
        size_t n = (size_t)avail < out_cap ? (size_t)avail : (out_cap > 0 ? out_cap - 1 : 0);
        if (n > 0 && out_buf) {
            memcpy(out_buf, (const char *)slot.serialRing.bytes + (avail - n), n);
            out_buf[n] = '\0';
        } else if (out_buf && out_cap > 0) {
            out_buf[0] = '\0';
        }
        if (out_len) *out_len = n;
        [slot.slotLock unlock];
    }
    return 0;
}

int vz_darwin_write_serial(const char *id, const char *data, size_t len) {
    LcVmSlot *slot = lookup_slot(id);
    if (!slot || !slot.serialInPipe || !data || len == 0) return -1;
    @autoreleasepool {
        NSData *d = [NSData dataWithBytes:data length:len];
        @try {
            [slot.serialInPipe.fileHandleForWriting writeData:d];
        } @catch (NSException *ex) {
            (void)ex;
            return -1;
        }
    }
    return 0;
}

void vz_darwin_shutdown_all(void) {
    ensure_vm_registry();
    @autoreleasepool {
        [g_vms_lock lock];
        NSArray *keys = [g_vms allKeys];
        [g_vms_lock unlock];
        for (NSString *k in keys) {
            vz_darwin_stop([k UTF8String], 1, NULL, 0);
        }
    }
}
