package today.honkai.oronix.usbbridge;

import android.app.PendingIntent;
import android.content.BroadcastReceiver;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageManager;
import android.hardware.usb.UsbDevice;
import android.hardware.usb.UsbDeviceConnection;
import android.hardware.usb.UsbManager;
import android.os.Build;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.ParcelFileDescriptor;
import android.os.Process;
import android.os.RemoteException;
import android.os.SystemClock;
import java.io.IOException;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Comparator;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;
import today.honkai.oronix.usb.UsbBridgeLogic;
import today.honkai.oronix.usb.UsbBridgeProtocol;

/**
 * Process-local state hub bridging Android {@link UsbManager}, {@link UsbBridgeIpcService},
 * {@link UsbBridgeSetupActivity}, and opt-in {@link UsbBridgeAttachActivity}.
 *
 * Locking invariant: {@link #lock} is a strict leaf mutex and is NEVER held across
 * Binder IPC ({@code linkToDeath}, {@code unlinkToDeath}, {@code isBinderAlive},
 * {@code FLAG_ONEWAY} callbacks), {@link UsbManager} calls, {@link PackageManager} calls,
 * {@code BroadcastReceiver} registration, or {@code SharedPreferences} I/O.
 */
final class UsbBridgeHub {
    static final String ACTION_USB_PERMISSION = "today.honkai.oronix.usbbridge.USB_PERMISSION";

    private static final String EXTRA_REQ_BUS = "today.honkai.oronix.usbbridge.REQ_BUS";
    private static final String EXTRA_REQ_DEV = "today.honkai.oronix.usbbridge.REQ_DEV";
    private static final String PREFS_NAME = "usbbridge_prefs";
    private static final String KEY_POLICY = "policy";
    private static final long AUTO_PROMPT_DEBOUNCE_MS = 1500L;
    private static final long ATTACH_NOTIFY_DEBOUNCE_MS = 500L;

    interface LocalListener {
        void onHubChanged();
    }

    private static final class CachedMeta {
        final String serial;
        final byte[] rawDescriptors;

        CachedMeta(String serial, byte[] rawDescriptors) {
            this.serial = serial != null ? serial : "";
            this.rawDescriptors = rawDescriptors != null ? rawDescriptors : new byte[0];
        }
    }

    private static final class SessionSnapshot {
        final UsbBridgeProtocol.CallbackProxy cb;
        final int token;
        final int statusFlags;

        SessionSnapshot(UsbBridgeProtocol.CallbackProxy cb, int token, int statusFlags) {
            this.cb = cb;
            this.token = token;
            this.statusFlags = statusFlags;
        }
    }

    private static final UsbBridgeHub INSTANCE = new UsbBridgeHub();

    static UsbBridgeHub getInstance() {
        return INSTANCE;
    }

    private final Object lock = new Object();
    private final AtomicInteger tokenGenerator = new AtomicInteger(0);
    private final AtomicBoolean receiverRegistered = new AtomicBoolean(false);
    private final Handler mainHandler = new Handler(Looper.getMainLooper());

    private volatile Context appContext;
    private volatile UsbManager usbManager;

    private boolean prefsLoaded = false;
    private boolean usbHostSupported = false;
    private boolean serviceReady = false;
    private boolean attachHandlerEnabled = false;
    private int policy = UsbBridgeLogic.POLICY_ASK;
    private int attachedCount = 0;

    private final Map<Long, CachedMeta> descriptorCache = new HashMap<>();
    private final Set<LocalListener> localListeners = new HashSet<>();

    private long lastAutoPromptKey = -1L;
    private long lastAutoPromptUptimeMs = 0L;
    private long lastAttachNotifyKey = -1L;
    private long lastAttachNotifyUptimeMs = 0L;

    private int activeSessionToken = 0;
    private int activeSessionUid = -1;
    private IBinder activeCallbackBinder = null;
    private UsbBridgeProtocol.CallbackProxy activeCallbackProxy = null;
    private IBinder.DeathRecipient activeDeathRecipient = null;

    private final BroadcastReceiver usbReceiver = new BroadcastReceiver() {
        @Override
        public void onReceive(Context context, Intent intent) {
            if (intent == null) return;
            String action = intent.getAction();
            if (action == null) return;
            UsbDevice dev = extractUsbDeviceExtra(intent);
            if (UsbManager.ACTION_USB_DEVICE_ATTACHED.equals(action)) {
                onUsbDeviceAttached(context, dev);
            } else if (UsbManager.ACTION_USB_DEVICE_DETACHED.equals(action)) {
                onUsbDeviceDetached(context, dev);
            } else if (ACTION_USB_PERMISSION.equals(action)) {
                onUsbPermissionBroadcast(context, intent, dev);
            }
        }
    };

    private UsbBridgeHub() {}

    void init(Context ctx) {
        if (ctx == null) return;
        Context app = ctx.getApplicationContext();
        if (app == null) app = ctx;
        this.appContext = app;

        UsbManager mgr = null;
        try {
            mgr = (UsbManager) app.getSystemService(Context.USB_SERVICE);
        } catch (Throwable ignored) {}
        this.usbManager = mgr;

        boolean hostFeature = false;
        try {
            PackageManager pm = app.getPackageManager();
            hostFeature = pm != null && pm.hasSystemFeature(PackageManager.FEATURE_USB_HOST);
        } catch (Throwable ignored) {}
        boolean attachEnabled = queryAttachHandlerEnabled(app);

        boolean needLoadPrefs;
        synchronized (lock) {
            usbHostSupported = hostFeature || (mgr != null);
            serviceReady = (mgr != null);
            attachHandlerEnabled = attachEnabled;
            needLoadPrefs = !prefsLoaded;
        }

        if (needLoadPrefs) {
            int loadedPolicy = UsbBridgeLogic.POLICY_ASK;
            try {
                String raw = app.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
                    .getString(KEY_POLICY, UsbBridgeLogic.policyToPref(UsbBridgeLogic.POLICY_ASK));
                loadedPolicy = UsbBridgeLogic.policyFromPref(raw);
            } catch (Throwable ignored) {}
            synchronized (lock) {
                if (!prefsLoaded) {
                    policy = loadedPolicy;
                    prefsLoaded = true;
                }
            }
        }

        ensureReceiverRegistered(app);
        refreshAttachedCount(mgr);
    }

    private void ensureReceiverRegistered(Context app) {
        if (!receiverRegistered.compareAndSet(false, true)) {
            return;
        }
        IntentFilter filter = new IntentFilter();
        filter.addAction(UsbManager.ACTION_USB_DEVICE_ATTACHED);
        filter.addAction(UsbManager.ACTION_USB_DEVICE_DETACHED);
        filter.addAction(ACTION_USB_PERMISSION);
        try {
            if (Build.VERSION.SDK_INT >= 33) {
                app.registerReceiver(usbReceiver, filter, Context.RECEIVER_NOT_EXPORTED);
            } else {
                registerReceiverLegacy(app, usbReceiver, filter);
            }
        } catch (Throwable t) {
            receiverRegistered.set(false);
        }
    }

    @SuppressWarnings("UnspecifiedRegisterReceiverFlag")
    private static void registerReceiverLegacy(
            Context app, BroadcastReceiver receiver, IntentFilter filter) {
        app.registerReceiver(receiver, filter);
    }

    void addLocalListener(LocalListener listener) {
        if (listener == null) return;
        synchronized (lock) {
            localListeners.add(listener);
        }
    }

    void removeLocalListener(LocalListener listener) {
        if (listener == null) return;
        synchronized (lock) {
            localListeners.remove(listener);
        }
    }

    private void notifyLocalListeners() {
        List<LocalListener> copy;
        synchronized (lock) {
            if (localListeners.isEmpty()) return;
            copy = new ArrayList<>(localListeners);
        }
        mainHandler.post(() -> {
            for (int i = 0; i < copy.size(); i++) {
                try {
                    copy.get(i).onHubChanged();
                } catch (Throwable ignored) {}
            }
        });
    }

    /* ======================== LOCAL POLICY & ATTACH HANDLER ======================== */

    int getPolicy() {
        synchronized (lock) {
            return policy;
        }
    }

    boolean isUsbHostSupported() {
        synchronized (lock) {
            return usbHostSupported;
        }
    }

    void setPolicy(Context ctx, int newPolicy) {
        int norm = UsbBridgeLogic.normalizePolicy(newPolicy);
        Context app = ctx != null ? ctx.getApplicationContext() : appContext;
        if (app != null) {
            try {
                app.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
                    .edit()
                    .putString(KEY_POLICY, UsbBridgeLogic.policyToPref(norm))
                    .apply();
            } catch (Throwable ignored) {}
        }
        SessionSnapshot snap = null;
        synchronized (lock) {
            int oldPolicy = policy;
            policy = norm;
            prefsLoaded = true;
            if (oldPolicy != norm && activeCallbackProxy != null && activeSessionToken > 0) {
                snap = new SessionSnapshot(activeCallbackProxy, activeSessionToken, statusFlagsLocked());
            }
        }
        if (snap != null) {
            sendStateChangedSafe(snap.cb, snap.token, snap.statusFlags);
            sendDevicesChangedSafe(snap.cb, snap.token, snap.statusFlags, UsbBridgeLogic.REASON_POLICY);
        }
        notifyLocalListeners();
    }

    boolean isAttachHandlerEnabled(Context ctx) {
        Context app = ctx != null ? ctx.getApplicationContext() : appContext;
        boolean enabled = app != null && queryAttachHandlerEnabled(app);
        synchronized (lock) {
            attachHandlerEnabled = enabled;
        }
        return enabled;
    }

    boolean setAttachHandlerEnabled(Context ctx, boolean enabled) {
        Context app = ctx != null ? ctx.getApplicationContext() : appContext;
        if (app == null) return false;
        try {
            PackageManager pm = app.getPackageManager();
            if (pm == null) return false;
            ComponentName cn = new ComponentName(app, UsbBridgeAttachActivity.class);
            pm.setComponentEnabledSetting(
                cn,
                enabled
                    ? PackageManager.COMPONENT_ENABLED_STATE_ENABLED
                    : PackageManager.COMPONENT_ENABLED_STATE_DISABLED,
                PackageManager.DONT_KILL_APP);
        } catch (Throwable t) {
            return false;
        }
        boolean actual = queryAttachHandlerEnabled(app);
        SessionSnapshot snap = null;
        synchronized (lock) {
            int oldStatus = statusFlagsLocked();
            attachHandlerEnabled = actual;
            int newStatus = statusFlagsLocked();
            if (newStatus != oldStatus && activeCallbackProxy != null && activeSessionToken > 0) {
                snap = new SessionSnapshot(activeCallbackProxy, activeSessionToken, newStatus);
            }
        }
        if (snap != null) {
            sendStateChangedSafe(snap.cb, snap.token, snap.statusFlags);
        }
        notifyLocalListeners();
        return actual == enabled;
    }

    private static boolean queryAttachHandlerEnabled(Context app) {
        try {
            PackageManager pm = app.getPackageManager();
            if (pm == null) return false;
            ComponentName cn = new ComponentName(app, UsbBridgeAttachActivity.class);
            int state = pm.getComponentEnabledSetting(cn);
            return state == PackageManager.COMPONENT_ENABLED_STATE_ENABLED;
        } catch (Throwable ignored) {
            return false;
        }
    }

    /* ======================== SESSION & STATUS ======================== */

    boolean isActiveSessionUid(int callingUid) {
        if (callingUid < Process.FIRST_APPLICATION_UID) return false;
        IBinder binder;
        synchronized (lock) {
            if (callingUid != activeSessionUid || activeSessionToken <= 0 || activeCallbackBinder == null) {
                return false;
            }
            binder = activeCallbackBinder;
        }
        return binder.isBinderAlive();
    }

    int getStatusFlags() {
        synchronized (lock) {
            return statusFlagsLocked();
        }
    }

    UsbBridgeProtocol.RegisterReply registerSession(
            int callerUid, int clientProtocolVersion, IBinder callbackBinder) {
        if (clientProtocolVersion != UsbBridgeLogic.PROTOCOL_VERSION || callbackBinder == null) {
            return new UsbBridgeProtocol.RegisterReply(
                UsbBridgeLogic.PROTOCOL_VERSION, 0, getStatusFlags());
        }

        int token = nextPositiveToken();
        final AtomicBoolean died = new AtomicBoolean(false);
        IBinder.DeathRecipient dr = () -> {
            died.set(true);
            onBinderDied(token);
        };
        try {
            callbackBinder.linkToDeath(dr, 0);
        } catch (RemoteException | RuntimeException e) {
            return new UsbBridgeProtocol.RegisterReply(
                UsbBridgeLogic.PROTOCOL_VERSION, 0, getStatusFlags());
        }

        boolean aliveNow = callbackBinder.isBinderAlive();
        IBinder oldBinder = null;
        IBinder.DeathRecipient oldDr = null;
        int statusFlags;
        boolean aborted = false;

        synchronized (lock) {
            if (died.get() || !aliveNow) {
                aborted = true;
                statusFlags = statusFlagsLocked();
            } else {
                oldBinder = activeCallbackBinder;
                oldDr = activeDeathRecipient;
                activeSessionToken = token;
                activeSessionUid = callerUid;
                activeCallbackBinder = callbackBinder;
                activeCallbackProxy = new UsbBridgeProtocol.CallbackProxy(callbackBinder);
                activeDeathRecipient = dr;
                statusFlags = statusFlagsLocked();
            }
        }

        if (aborted) {
            unlinkQuietly(callbackBinder, dr);
            return new UsbBridgeProtocol.RegisterReply(
                UsbBridgeLogic.PROTOCOL_VERSION, 0, statusFlags);
        }

        if (oldBinder != null && oldDr != null) {
            unlinkQuietly(oldBinder, oldDr);
        }
        return new UsbBridgeProtocol.RegisterReply(
            UsbBridgeLogic.PROTOCOL_VERSION, token, statusFlags);
    }

    void unregisterSession(int callerUid, int sessionToken) {
        IBinder oldBinder = null;
        IBinder.DeathRecipient oldDr = null;
        synchronized (lock) {
            if (sessionToken != activeSessionToken || callerUid != activeSessionUid) {
                return;
            }
            oldBinder = activeCallbackBinder;
            oldDr = activeDeathRecipient;
            clearSessionLocked();
        }
        if (oldBinder != null && oldDr != null) {
            unlinkQuietly(oldBinder, oldDr);
        }
    }

    void clearSessionOnUnbind() {
        IBinder oldBinder = null;
        IBinder.DeathRecipient oldDr = null;
        synchronized (lock) {
            if (activeSessionToken <= 0 && activeCallbackBinder == null) {
                return;
            }
            oldBinder = activeCallbackBinder;
            oldDr = activeDeathRecipient;
            clearSessionLocked();
        }
        if (oldBinder != null && oldDr != null) {
            unlinkQuietly(oldBinder, oldDr);
        }
    }

    private void onBinderDied(int sessionToken) {
        onSessionRemoteFailed(sessionToken);
    }

    private void onSessionRemoteFailed(int sessionToken) {
        IBinder oldBinder = null;
        IBinder.DeathRecipient oldDr = null;
        synchronized (lock) {
            if (sessionToken != activeSessionToken) return;
            oldBinder = activeCallbackBinder;
            oldDr = activeDeathRecipient;
            clearSessionLocked();
        }
        if (oldBinder != null && oldDr != null) {
            unlinkQuietly(oldBinder, oldDr);
        }
    }

    private void clearSessionLocked() {
        activeSessionToken = 0;
        activeSessionUid = -1;
        activeCallbackBinder = null;
        activeCallbackProxy = null;
        activeDeathRecipient = null;
    }

    private boolean isAuthorizedSessionLocked(int callerUid, int sessionToken) {
        return sessionToken > 0
            && sessionToken == activeSessionToken
            && callerUid == activeSessionUid
            && activeCallbackProxy != null;
    }

    private int statusFlagsLocked() {
        return UsbBridgeLogic.packStatusFlags(
            usbHostSupported, serviceReady, attachHandlerEnabled, policy, attachedCount);
    }

    /* ======================== USB ENUMERATION & DESCRIPTOR CACHE ======================== */

    UsbBridgeProtocol.ListDevicesReply listDevicesIpc(Context ctx, int callerUid, int sessionToken) {
        init(ctx);
        synchronized (lock) {
            if (!isAuthorizedSessionLocked(callerUid, sessionToken)
                    || policy == UsbBridgeLogic.POLICY_OFF) {
                return new UsbBridgeProtocol.ListDevicesReply(
                    statusFlagsLocked(), Collections.emptyList());
            }
        }
        List<UsbBridgeLogic.UsbDeviceInfo> devs = snapshotDevices(usbManager);
        int sf;
        synchronized (lock) {
            if (policy == UsbBridgeLogic.POLICY_OFF) {
                return new UsbBridgeProtocol.ListDevicesReply(
                    statusFlagsLocked(), Collections.emptyList());
            }
            sf = statusFlagsLocked();
        }
        return new UsbBridgeProtocol.ListDevicesReply(sf, devs);
    }

    List<UsbBridgeLogic.UsbDeviceInfo> listDevicesLocal(Context ctx) {
        init(ctx);
        return snapshotDevices(usbManager);
    }

    private void refreshAttachedCount(UsbManager mgr) {
        if (mgr == null) {
            synchronized (lock) {
                attachedCount = 0;
                descriptorCache.clear();
            }
            return;
        }
        Map<String, UsbDevice> map = safeGetDeviceList(mgr);
        int validCount = 0;
        Set<Long> liveKeys = new HashSet<>();
        if (map != null) {
            for (UsbDevice dev : map.values()) {
                if (dev == null) continue;
                UsbBridgeLogic.BusDev bd = UsbBridgeLogic.parseBusDevFromDeviceName(dev.getDeviceName());
                if (bd == null) continue;
                validCount++;
                if (safeHasPermission(mgr, dev)) {
                    liveKeys.add(cacheKey(bd.bus, bd.dev, dev.getVendorId(), dev.getProductId()));
                }
            }
        }
        synchronized (lock) {
            attachedCount = Math.min(validCount, UsbBridgeLogic.MAX_DEVICES);
            descriptorCache.keySet().retainAll(liveKeys);
        }
    }

    private List<UsbBridgeLogic.UsbDeviceInfo> snapshotDevices(UsbManager mgr) {
        if (mgr == null) {
            synchronized (lock) {
                attachedCount = 0;
                descriptorCache.clear();
            }
            return Collections.emptyList();
        }
        Map<String, UsbDevice> map = safeGetDeviceList(mgr);
        if (map == null || map.isEmpty()) {
            synchronized (lock) {
                attachedCount = 0;
                descriptorCache.clear();
            }
            return Collections.emptyList();
        }

        List<UsbBridgeLogic.UsbDeviceInfo> out = new ArrayList<>();
        Set<Long> authorizedKeys = new HashSet<>();

        for (UsbDevice dev : map.values()) {
            if (dev == null) continue;
            UsbBridgeLogic.BusDev bd = UsbBridgeLogic.parseBusDevFromDeviceName(dev.getDeviceName());
            if (bd == null) continue;

            int vid = dev.getVendorId() & 0xFFFF;
            int pid = dev.getProductId() & 0xFFFF;
            boolean hasPerm = safeHasPermission(mgr, dev);
            long key = cacheKey(bd.bus, bd.dev, vid, pid);

            String manufacturer = safeGetManufacturer(dev);
            String product = safeGetProduct(dev);
            String serial = "";
            byte[] rawDesc = null;

            if (hasPerm) {
                authorizedKeys.add(key);
                CachedMeta cached;
                synchronized (lock) {
                    cached = descriptorCache.get(key);
                }
                if (cached == null) {
                    cached = probeAuthorizedMeta(mgr, dev);
                    if (cached != null) {
                        synchronized (lock) {
                            descriptorCache.put(key, cached);
                        }
                    }
                }
                if (cached != null) {
                    serial = cached.serial;
                    rawDesc = cached.rawDescriptors;
                }
                if (serial.isEmpty()) {
                    serial = safeGetSerial(dev);
                }
            }

            out.add(new UsbBridgeLogic.UsbDeviceInfo(
                bd.bus, bd.dev, vid, pid,
                dev.getDeviceClass(), dev.getDeviceSubclass(), dev.getDeviceProtocol(),
                dev.getInterfaceCount(), hasPerm,
                manufacturer, product, serial, rawDesc));
        }

        Collections.sort(out, new Comparator<UsbBridgeLogic.UsbDeviceInfo>() {
            @Override
            public int compare(UsbBridgeLogic.UsbDeviceInfo a, UsbBridgeLogic.UsbDeviceInfo b) {
                int c = Integer.compare(a.busNum, b.busNum);
                return c != 0 ? c : Integer.compare(a.devNum, b.devNum);
            }
        });
        if (out.size() > UsbBridgeLogic.MAX_DEVICES) {
            out = new ArrayList<>(out.subList(0, UsbBridgeLogic.MAX_DEVICES));
        }

        synchronized (lock) {
            attachedCount = out.size();
            descriptorCache.keySet().retainAll(authorizedKeys);
        }
        return out;
    }

    private CachedMeta probeAuthorizedMeta(UsbManager mgr, UsbDevice dev) {
        String serial = safeGetSerial(dev);
        byte[] raw = null;
        UsbDeviceConnection conn = null;
        try {
            conn = mgr.openDevice(dev);
            if (conn != null) {
                raw = conn.getRawDescriptors();
                if (serial.isEmpty()) {
                    String connSerial = conn.getSerial();
                    if (connSerial != null) {
                        serial = UsbBridgeLogic.sanitizeSingleLine(
                            connSerial, UsbBridgeLogic.MAX_STRING_LEN);
                    }
                }
            }
        } catch (SecurityException ignored) {
            return null;
        } catch (Throwable ignored) {
        } finally {
            if (conn != null) {
                try {
                    conn.close();
                } catch (Throwable ignored) {}
            }
        }
        if (raw == null || raw.length < 18) {
            /* Never cache missing/truncated descriptors so subsequent queries retry cleanly. */
            return null;
        }
        if (raw.length > UsbBridgeLogic.MAX_RAW_DESC_BYTES) {
            byte[] trimmed = new byte[UsbBridgeLogic.MAX_RAW_DESC_BYTES];
            System.arraycopy(raw, 0, trimmed, 0, trimmed.length);
            raw = trimmed;
        }
        return new CachedMeta(serial, raw);
    }

    /* ======================== PERMISSION & DEVICE OPEN ======================== */

    int requestPermissionIpc(
            Context ctx, int callerUid, int sessionToken, int busNum, int devNum) {
        init(ctx);
        synchronized (lock) {
            if (!isAuthorizedSessionLocked(callerUid, sessionToken)) {
                return UsbBridgeLogic.PERM_SECURITY_ERROR;
            }
            if (policy == UsbBridgeLogic.POLICY_OFF) {
                return UsbBridgeLogic.PERM_DENIED_OR_DISABLED;
            }
        }
        return requestPermissionInternal(ctx, busNum, devNum);
    }

    int requestPermissionLocal(Context ctx, int busNum, int devNum) {
        init(ctx);
        return requestPermissionInternal(ctx, busNum, devNum);
    }

    private int requestPermissionInternal(Context ctx, int busNum, int devNum) {
        if (!UsbBridgeLogic.isValidBusDev(busNum, devNum)) {
            return UsbBridgeLogic.PERM_NO_DEVICE;
        }
        UsbManager mgr = this.usbManager;
        Context app = ctx != null ? ctx.getApplicationContext() : appContext;
        if (mgr == null || app == null) {
            return UsbBridgeLogic.PERM_DENIED_OR_DISABLED;
        }
        UsbDevice dev = findUsbDevice(mgr, busNum, devNum);
        if (dev == null) {
            return UsbBridgeLogic.PERM_NO_DEVICE;
        }
        if (safeHasPermission(mgr, dev)) {
            warmCacheForDevice(mgr, dev, busNum, devNum);
            return UsbBridgeLogic.PERM_GRANTED;
        }
        try {
            PendingIntent pi = buildPermissionPendingIntent(app, busNum, devNum);
            mgr.requestPermission(dev, pi);
            return UsbBridgeLogic.PERM_PROMPT_SHOWN;
        } catch (SecurityException se) {
            return UsbBridgeLogic.PERM_SECURITY_ERROR;
        } catch (Throwable t) {
            return UsbBridgeLogic.PERM_DENIED_OR_DISABLED;
        }
    }

    UsbBridgeProtocol.OpenDeviceReply openDeviceIpc(
            Context ctx, int callerUid, int sessionToken, int busNum, int devNum, int openFlags) {
        init(ctx);
        synchronized (lock) {
            if (!isAuthorizedSessionLocked(callerUid, sessionToken)) {
                return new UsbBridgeProtocol.OpenDeviceReply(UsbBridgeLogic.OPEN_ERR_SECURITY, null);
            }
            if (policy == UsbBridgeLogic.POLICY_OFF) {
                return new UsbBridgeProtocol.OpenDeviceReply(UsbBridgeLogic.OPEN_ERR_DISABLED, null);
            }
        }
        if (!UsbBridgeLogic.isValidBusDev(busNum, devNum)) {
            return new UsbBridgeProtocol.OpenDeviceReply(UsbBridgeLogic.OPEN_ERR_INVALID_ARGS, null);
        }
        UsbManager mgr = this.usbManager;
        if (mgr == null) {
            return new UsbBridgeProtocol.OpenDeviceReply(UsbBridgeLogic.OPEN_ERR_NO_DEVICE, null);
        }
        UsbDevice dev = findUsbDevice(mgr, busNum, devNum);
        if (dev == null) {
            return new UsbBridgeProtocol.OpenDeviceReply(UsbBridgeLogic.OPEN_ERR_NO_DEVICE, null);
        }
        if (!safeHasPermission(mgr, dev)) {
            return new UsbBridgeProtocol.OpenDeviceReply(UsbBridgeLogic.OPEN_ERR_NO_PERMISSION, null);
        }

        UsbDeviceConnection conn = null;
        try {
            conn = mgr.openDevice(dev);
            if (conn == null) {
                return new UsbBridgeProtocol.OpenDeviceReply(
                    UsbBridgeLogic.OPEN_ERR_OPEN_FAILED, null);
            }
            int rawFd = conn.getFileDescriptor();
            if (rawFd < 0) {
                return new UsbBridgeProtocol.OpenDeviceReply(
                    UsbBridgeLogic.OPEN_ERR_OPEN_FAILED, null);
            }
            /* Opportunistically populate descriptorCache from the already-open connection if missed. */
            long key = cacheKey(busNum, devNum, dev.getVendorId(), dev.getProductId());
            boolean needCache;
            synchronized (lock) {
                needCache = !descriptorCache.containsKey(key);
            }
            if (needCache) {
                try {
                    byte[] rawDesc = conn.getRawDescriptors();
                    if (rawDesc != null && rawDesc.length >= 18) {
                        if (rawDesc.length > UsbBridgeLogic.MAX_RAW_DESC_BYTES) {
                            byte[] trimmed = new byte[UsbBridgeLogic.MAX_RAW_DESC_BYTES];
                            System.arraycopy(rawDesc, 0, trimmed, 0, trimmed.length);
                            rawDesc = trimmed;
                        }
                        String ser = safeGetSerial(dev);
                        if (ser.isEmpty()) {
                            String cser = conn.getSerial();
                            if (cser != null) {
                                ser = UsbBridgeLogic.sanitizeSingleLine(
                                    cser, UsbBridgeLogic.MAX_STRING_LEN);
                            }
                        }
                        synchronized (lock) {
                            descriptorCache.put(key, new CachedMeta(ser, rawDesc));
                        }
                    }
                } catch (Throwable ignored) {}
            }
            ParcelFileDescriptor pfd = ParcelFileDescriptor.fromFd(rawFd);
            synchronized (lock) {
                if (policy == UsbBridgeLogic.POLICY_OFF) {
                    UsbBridgeProtocol.closeQuietly(pfd);
                    return new UsbBridgeProtocol.OpenDeviceReply(
                        UsbBridgeLogic.OPEN_ERR_DISABLED, null);
                }
            }
            return new UsbBridgeProtocol.OpenDeviceReply(UsbBridgeLogic.OPEN_OK, pfd);
        } catch (SecurityException se) {
            return new UsbBridgeProtocol.OpenDeviceReply(UsbBridgeLogic.OPEN_ERR_SECURITY, null);
        } catch (IOException ioe) {
            return new UsbBridgeProtocol.OpenDeviceReply(UsbBridgeLogic.OPEN_ERR_OPEN_FAILED, null);
        } catch (Throwable t) {
            return new UsbBridgeProtocol.OpenDeviceReply(UsbBridgeLogic.OPEN_ERR_OPEN_FAILED, null);
        } finally {
            if (conn != null) {
                try {
                    conn.close();
                } catch (Throwable ignored) {}
            }
        }
    }

    /* ======================== USB LIFECYCLE EVENTS ======================== */

    void onUsbDeviceAttached(Context ctx, UsbDevice dev) {
        onUsbDeviceAttached(ctx, dev, false);
    }

    void onUsbDeviceAttached(Context ctx, UsbDevice dev, boolean fromActivity) {
        init(ctx);
        UsbManager mgr = this.usbManager;
        refreshAttachedCount(mgr);

        /* Always verify an incoming UsbDevice against live UsbManager.getDeviceList() so an
         * untrusted third-party caller launching exported UsbBridgeAttachActivity with a forged
         * Parcelable extra cannot trigger permission prompts, open devices, or DoS IPC. */
        UsbBridgeLogic.BusDev bd = dev != null
            ? UsbBridgeLogic.parseBusDevFromDeviceName(dev.getDeviceName()) : null;
        UsbDevice liveDev = null;
        if (dev != null && bd != null && mgr != null) {
            UsbDevice candidate = findUsbDevice(mgr, bd.bus, bd.dev);
            if (candidate != null
                    && candidate.getVendorId() == dev.getVendorId()
                    && candidate.getProductId() == dev.getProductId()) {
                liveDev = candidate;
            }
        }
        if (fromActivity && liveDev == null) {
            return;
        }

        int curPolicy;
        synchronized (lock) {
            curPolicy = policy;
        }
        if (curPolicy == UsbBridgeLogic.POLICY_OFF) {
            notifyLocalListeners();
            return;
        }

        boolean shouldAutoPrompt = false;
        boolean shouldNotifyIpc = true;
        if (liveDev != null && bd != null && mgr != null) {
            long key = cacheKey(bd.bus, bd.dev, liveDev.getVendorId(), liveDev.getProductId());
            long now = SystemClock.uptimeMillis();
            if (fromActivity) {
                synchronized (lock) {
                    if (key == lastAttachNotifyKey
                            && (now - lastAttachNotifyUptimeMs) < ATTACH_NOTIFY_DEBOUNCE_MS) {
                        shouldNotifyIpc = false;
                    } else {
                        lastAttachNotifyKey = key;
                        lastAttachNotifyUptimeMs = now;
                    }
                }
            }
            if (!safeHasPermission(mgr, liveDev)) {
                synchronized (lock) {
                    if (policy == UsbBridgeLogic.POLICY_ALLOW_ATTACH
                            && (key != lastAutoPromptKey
                                || (now - lastAutoPromptUptimeMs) >= AUTO_PROMPT_DEBOUNCE_MS)) {
                        lastAutoPromptKey = key;
                        lastAutoPromptUptimeMs = now;
                        shouldAutoPrompt = true;
                    }
                }
            } else {
                warmCacheForDevice(mgr, liveDev, bd.bus, bd.dev);
            }
        }

        if (shouldAutoPrompt && appContext != null && liveDev != null) {
            try {
                PendingIntent pi = buildPermissionPendingIntent(appContext, bd.bus, bd.dev);
                mgr.requestPermission(liveDev, pi);
            } catch (Throwable ignored) {}
        }

        if (shouldNotifyIpc) {
            SessionSnapshot snap = snapshotActiveSession();
            if (snap != null) {
                sendDevicesChangedSafe(
                    snap.cb, snap.token, snap.statusFlags, UsbBridgeLogic.REASON_ATTACHED);
            }
        }
        notifyLocalListeners();
    }

    void onUsbDeviceDetached(Context ctx, UsbDevice dev) {
        init(ctx);
        if (dev != null) {
            UsbBridgeLogic.BusDev bd = UsbBridgeLogic.parseBusDevFromDeviceName(dev.getDeviceName());
            if (bd != null) {
                long key = cacheKey(bd.bus, bd.dev, dev.getVendorId(), dev.getProductId());
                synchronized (lock) {
                    descriptorCache.remove(key);
                }
            }
        }
        refreshAttachedCount(usbManager);
        SessionSnapshot snap = snapshotActiveSession();
        if (snap != null) {
            sendDevicesChangedSafe(
                snap.cb, snap.token, snap.statusFlags, UsbBridgeLogic.REASON_DETACHED);
        }
        notifyLocalListeners();
    }

    private void onUsbPermissionBroadcast(Context ctx, Intent intent, UsbDevice dev) {
        init(ctx);
        UsbManager mgr = this.usbManager;
        boolean intentGranted = intent.getBooleanExtra(UsbManager.EXTRA_PERMISSION_GRANTED, false);
        boolean actualGranted = dev != null && mgr != null && safeHasPermission(mgr, dev);
        boolean granted = intentGranted && actualGranted;

        UsbBridgeLogic.BusDev bd = dev != null
            ? UsbBridgeLogic.parseBusDevFromDeviceName(dev.getDeviceName()) : null;
        if (bd == null) {
            int reqBus = intent.getIntExtra(EXTRA_REQ_BUS, -1);
            int reqDev = intent.getIntExtra(EXTRA_REQ_DEV, -1);
            if (UsbBridgeLogic.isValidBusDev(reqBus, reqDev)) {
                bd = new UsbBridgeLogic.BusDev(reqBus, reqDev);
            }
        }
        if (dev != null && bd != null && mgr != null) {
            if (granted) {
                warmCacheForDevice(mgr, dev, bd.bus, bd.dev);
            } else {
                long key = cacheKey(bd.bus, bd.dev, dev.getVendorId(), dev.getProductId());
                synchronized (lock) {
                    descriptorCache.remove(key);
                }
            }
        }
        refreshAttachedCount(mgr);

        SessionSnapshot snap = snapshotActiveSession();
        if (snap != null) {
            if (bd != null) {
                sendPermissionResultSafe(snap.cb, snap.token, bd.bus, bd.dev, granted);
            }
            sendDevicesChangedSafe(
                snap.cb, snap.token, snap.statusFlags, UsbBridgeLogic.REASON_PERMISSION);
        }
        notifyLocalListeners();
    }

    private void warmCacheForDevice(UsbManager mgr, UsbDevice dev, int busNum, int devNum) {
        long key = cacheKey(busNum, devNum, dev.getVendorId(), dev.getProductId());
        synchronized (lock) {
            if (descriptorCache.containsKey(key)) return;
        }
        CachedMeta meta = probeAuthorizedMeta(mgr, dev);
        if (meta != null) {
            synchronized (lock) {
                descriptorCache.put(key, meta);
            }
        }
    }

    /* ======================== CALLBACK DISPATCH ======================== */

    private SessionSnapshot snapshotActiveSession() {
        synchronized (lock) {
            if (activeCallbackProxy == null || activeSessionToken <= 0) {
                return null;
            }
            return new SessionSnapshot(activeCallbackProxy, activeSessionToken, statusFlagsLocked());
        }
    }

    private void sendStateChangedSafe(
            UsbBridgeProtocol.CallbackProxy cb, int tok, int statusFlags) {
        try {
            cb.sendStateChanged(tok, statusFlags);
        } catch (RemoteException | RuntimeException e) {
            onSessionRemoteFailed(tok);
        }
    }

    private void sendDevicesChangedSafe(
            UsbBridgeProtocol.CallbackProxy cb, int tok, int statusFlags, int reasonCode) {
        try {
            cb.sendDevicesChanged(tok, statusFlags, reasonCode);
        } catch (RemoteException | RuntimeException e) {
            onSessionRemoteFailed(tok);
        }
    }

    private void sendPermissionResultSafe(
            UsbBridgeProtocol.CallbackProxy cb, int tok, int busNum, int devNum, boolean granted) {
        try {
            cb.sendPermissionResult(tok, busNum, devNum, granted);
        } catch (RemoteException | RuntimeException e) {
            onSessionRemoteFailed(tok);
        }
    }

    /* ======================== INTERNAL UTILITIES ======================== */

    private static PendingIntent buildPermissionPendingIntent(
            Context app, int busNum, int devNum) {
        Intent permIntent = new Intent(ACTION_USB_PERMISSION);
        permIntent.setPackage(app.getPackageName());
        permIntent.putExtra(EXTRA_REQ_BUS, busNum);
        permIntent.putExtra(EXTRA_REQ_DEV, devNum);
        int piFlags = PendingIntent.FLAG_UPDATE_CURRENT;
        if (Build.VERSION.SDK_INT >= 31) {
            piFlags |= PendingIntent.FLAG_MUTABLE;
        }
        int reqCode = ((busNum & 0xFF) << 8) | (devNum & 0xFF);
        return PendingIntent.getBroadcast(app, reqCode, permIntent, piFlags);
    }

    static UsbDevice extractUsbDeviceExtra(Intent intent) {
        if (intent == null) return null;
        try {
            if (Build.VERSION.SDK_INT >= 33) {
                return intent.getParcelableExtra(UsbManager.EXTRA_DEVICE, UsbDevice.class);
            }
            return extractUsbDeviceExtraLegacy(intent);
        } catch (Throwable ignored) {
            return null;
        }
    }

    @SuppressWarnings("deprecation")
    private static UsbDevice extractUsbDeviceExtraLegacy(Intent intent) {
        return intent.getParcelableExtra(UsbManager.EXTRA_DEVICE);
    }

    private static UsbDevice findUsbDevice(UsbManager mgr, int busNum, int devNum) {
        Map<String, UsbDevice> map = safeGetDeviceList(mgr);
        if (map == null || map.isEmpty()) return null;
        String targetPath = UsbBridgeLogic.formatDevicePath(busNum, devNum);
        UsbDevice direct = map.get(targetPath);
        if (direct != null) return direct;
        for (UsbDevice dev : map.values()) {
            if (dev == null) continue;
            UsbBridgeLogic.BusDev bd = UsbBridgeLogic.parseBusDevFromDeviceName(dev.getDeviceName());
            if (bd != null && bd.bus == busNum && bd.dev == devNum) {
                return dev;
            }
        }
        return null;
    }

    private static Map<String, UsbDevice> safeGetDeviceList(UsbManager mgr) {
        try {
            return mgr.getDeviceList();
        } catch (Throwable ignored) {
            return null;
        }
    }

    private static boolean safeHasPermission(UsbManager mgr, UsbDevice dev) {
        try {
            return mgr.hasPermission(dev);
        } catch (Throwable ignored) {
            return false;
        }
    }

    private static String safeGetManufacturer(UsbDevice dev) {
        try {
            return UsbBridgeLogic.sanitizeSingleLine(
                dev.getManufacturerName(), UsbBridgeLogic.MAX_STRING_LEN);
        } catch (Throwable ignored) {
            return "";
        }
    }

    private static String safeGetProduct(UsbDevice dev) {
        try {
            return UsbBridgeLogic.sanitizeSingleLine(
                dev.getProductName(), UsbBridgeLogic.MAX_STRING_LEN);
        } catch (Throwable ignored) {
            return "";
        }
    }

    private static String safeGetSerial(UsbDevice dev) {
        try {
            return UsbBridgeLogic.sanitizeSingleLine(
                dev.getSerialNumber(), UsbBridgeLogic.MAX_STRING_LEN);
        } catch (SecurityException ignored) {
            return "";
        } catch (Throwable ignored) {
            return "";
        }
    }

    private static long cacheKey(int bus, int dev, int vid, int pid) {
        return (((long) (bus & 0xFF)) << 40)
            | (((long) (dev & 0xFF)) << 32)
            | (((long) (vid & 0xFFFF)) << 16)
            | ((long) (pid & 0xFFFF));
    }

    private int nextPositiveToken() {
        for (;;) {
            int cur = tokenGenerator.get();
            int next = (cur >= Integer.MAX_VALUE - 1) ? 1 : cur + 1;
            if (tokenGenerator.compareAndSet(cur, next)) return next;
        }
    }

    private static void unlinkQuietly(IBinder binder, IBinder.DeathRecipient dr) {
        try {
            binder.unlinkToDeath(dr, 0);
        } catch (Throwable ignored) {}
    }
}
