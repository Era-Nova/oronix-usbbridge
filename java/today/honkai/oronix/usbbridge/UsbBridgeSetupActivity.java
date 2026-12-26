package today.honkai.oronix.usbbridge;

import android.app.Activity;
import android.content.Intent;
import android.content.res.ColorStateList;
import android.content.res.Configuration;
import android.graphics.Color;
import android.graphics.Insets;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.RippleDrawable;
import android.os.Build;
import android.os.Bundle;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowInsets;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;
import java.util.List;
import today.honkai.oronix.usb.UsbBridgeLogic;
import today.honkai.oronix.usb.UsbBridgeVerifier;

/**
 * Minimal, zero-AndroidX DayNight setup, policy, and live USB device authorization
 * Activity for Oronix UsbBridge.
 */
public final class UsbBridgeSetupActivity extends Activity {
    private boolean dark;
    private int bgColor;
    private int surfaceColor;
    private int strokeColor;
    private int textPrimary;
    private int textSecondary;
    private int accent;
    private int accentSoft;
    private int accentText;
    private int greenBg;
    private int greenFg;
    private int amberBg;
    private int amberFg;
    private int mutedBg;
    private int rippleColor;

    private ScrollView scrollView;
    private LinearLayout contentCol;

    private final UsbBridgeHub.LocalListener hubListener = this::renderStatus;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        UsbBridgeHub.getInstance().init(this);
        resolveThemeColors();
        buildRoot();
        renderStatus();
    }

    @Override
    protected void onStart() {
        super.onStart();
        UsbBridgeHub.getInstance().addLocalListener(hubListener);
    }

    @Override
    protected void onResume() {
        super.onResume();
        resolveThemeColors();
        renderStatus();
    }

    @Override
    protected void onStop() {
        UsbBridgeHub.getInstance().removeLocalListener(hubListener);
        super.onStop();
    }

    @Override
    public void onConfigurationChanged(Configuration newConfig) {
        super.onConfigurationChanged(newConfig);
        resolveThemeColors();
        if (scrollView != null) scrollView.setBackgroundColor(bgColor);
        renderStatus();
    }

    private void resolveThemeColors() {
        int night = getResources().getConfiguration().uiMode & Configuration.UI_MODE_NIGHT_MASK;
        dark = (night == Configuration.UI_MODE_NIGHT_YES);
        if (dark) {
            bgColor = 0xFF0E1013;
            surfaceColor = 0xFF171B21;
            strokeColor = 0xFF262C36;
            textPrimary = 0xFFF3F4F6;
            textSecondary = 0xFF9CA3AF;
            accent = 0xFF38BDF8;
            accentSoft = 0xFF142A3A;
            accentText = 0xFF7DD3FC;
            greenBg = 0xFF132E22;
            greenFg = 0xFF34D399;
            amberBg = 0xFF3B2A12;
            amberFg = 0xFFFBBF24;
            mutedBg = 0xFF222730;
            rippleColor = 0x26FFFFFF;
        } else {
            bgColor = 0xFFF4F5F7;
            surfaceColor = 0xFFFFFFFF;
            strokeColor = 0xFFE5E7EB;
            textPrimary = 0xFF111827;
            textSecondary = 0xFF6B7280;
            accent = 0xFF0284C7;
            accentSoft = 0xFFE0F2FE;
            accentText = 0xFF0369A1;
            greenBg = 0xFFDCFCE7;
            greenFg = 0xFF15803D;
            amberBg = 0xFFFEF3C7;
            amberFg = 0xFFB45309;
            mutedBg = 0xFFF3F4F6;
            rippleColor = 0x18000000;
        }
    }

    private void buildRoot() {
        scrollView = new ScrollView(this);
        scrollView.setBackgroundColor(bgColor);
        scrollView.setFillViewport(true);

        contentCol = new LinearLayout(this);
        contentCol.setOrientation(LinearLayout.VERTICAL);
        int pad = dp(20);
        contentCol.setPadding(pad, dp(24), pad, dp(28));
        scrollView.addView(contentCol, new ViewGroup.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        installInsets(scrollView);
        setContentView(scrollView);
    }

    private void installInsets(View target) {
        if (Build.VERSION.SDK_INT >= 30) {
            target.setOnApplyWindowInsetsListener((v, insets) -> {
                Insets bars = insets.getInsets(
                    WindowInsets.Type.systemBars() | WindowInsets.Type.displayCutout());
                v.setPadding(bars.left, bars.top, bars.right, bars.bottom);
                return WindowInsets.CONSUMED;
            });
            target.requestApplyInsets();
        } else {
            installLegacyInsets(target);
        }
    }

    @SuppressWarnings("deprecation")
    private void installLegacyInsets(View target) {
        target.setFitsSystemWindows(true);
    }

    private void renderStatus() {
        if (contentCol == null || isFinishing()) return;
        contentCol.removeAllViews();

        UsbBridgeHub hub = UsbBridgeHub.getInstance();
        List<UsbBridgeLogic.UsbDeviceInfo> devices = hub.listDevicesLocal(this);
        boolean usbHost = hub.isUsbHostSupported();
        int curPolicy = hub.getPolicy();
        boolean attachEnabled = hub.isAttachHandlerEnabled(this);

        boolean hostInstalled = UsbBridgeVerifier.isPackageInstalled(
            this, UsbBridgeLogic.HOST_PACKAGE);
        boolean hostVerified = hostInstalled
            && UsbBridgeVerifier.verifyInstalledPackage(this, UsbBridgeLogic.HOST_PACKAGE);

        TextView titleTv = makeText(getString(R.string.app_name), 24f, textPrimary, Typeface.DEFAULT_BOLD);
        contentCol.addView(titleTv);

        TextView subTv = makeText(getString(R.string.setup_subtitle), 14f, textSecondary, Typeface.DEFAULT);
        subTv.setPadding(0, dp(4), 0, dp(18));
        contentCol.addView(subTv);

        /* Status Card */
        LinearLayout statusCard = makeCard();
        statusCard.addView(makeStatusRow(
            getString(R.string.status_usb_title),
            getString(usbHost ? R.string.status_usb_supported_sub : R.string.status_usb_unavailable_sub),
            getString(usbHost ? R.string.status_usb_supported : R.string.status_usb_unavailable),
            usbHost ? greenBg : amberBg,
            usbHost ? greenFg : amberFg));
        statusCard.addView(makeDivider());

        String hostBadge;
        int hostBadgeBg;
        int hostBadgeFg;
        String hostSub;
        if (hostVerified) {
            hostBadge = getString(R.string.status_host_verified);
            hostBadgeBg = greenBg;
            hostBadgeFg = greenFg;
            hostSub = getString(R.string.status_host_verified_sub);
        } else if (hostInstalled) {
            hostBadge = getString(R.string.status_host_mismatch);
            hostBadgeBg = amberBg;
            hostBadgeFg = amberFg;
            hostSub = getString(R.string.status_host_mismatch_sub);
        } else {
            hostBadge = getString(R.string.status_host_missing);
            hostBadgeBg = mutedBg;
            hostBadgeFg = textSecondary;
            hostSub = getString(R.string.status_host_missing_sub);
        }
        statusCard.addView(makeStatusRow(
            getString(R.string.status_host_title), hostSub, hostBadge, hostBadgeBg, hostBadgeFg));
        contentCol.addView(statusCard, matchWrapMargins(0, 0, 0, 14));

        /* Companion Access Policy Card */
        LinearLayout policyCard = makeCard();
        LinearLayout policyHdr = new LinearLayout(this);
        policyHdr.setOrientation(LinearLayout.VERTICAL);
        policyHdr.setPadding(dp(16), dp(14), dp(16), dp(10));
        policyHdr.addView(makeText(
            getString(R.string.policy_title), 15f, textPrimary, Typeface.DEFAULT_BOLD));
        TextView policySub = makeText(
            getString(R.string.policy_sub), 12.5f, textSecondary, Typeface.DEFAULT);
        policySub.setLineSpacing(dp(2), 1f);
        policySub.setPadding(0, dp(4), 0, 0);
        policyHdr.addView(policySub);
        policyCard.addView(policyHdr);
        policyCard.addView(makeDivider());
        policyCard.addView(makePolicyOptionRow(
            UsbBridgeLogic.POLICY_OFF, curPolicy == UsbBridgeLogic.POLICY_OFF,
            getString(R.string.policy_opt_off_title), getString(R.string.policy_opt_off_sub)));
        policyCard.addView(makeDivider());
        policyCard.addView(makePolicyOptionRow(
            UsbBridgeLogic.POLICY_ASK, curPolicy == UsbBridgeLogic.POLICY_ASK,
            getString(R.string.policy_opt_ask_title), getString(R.string.policy_opt_ask_sub)));
        policyCard.addView(makeDivider());
        policyCard.addView(makePolicyOptionRow(
            UsbBridgeLogic.POLICY_ALLOW_ATTACH, curPolicy == UsbBridgeLogic.POLICY_ALLOW_ATTACH,
            getString(R.string.policy_opt_allow_attach_title),
            getString(R.string.policy_opt_allow_attach_sub)));
        contentCol.addView(policyCard, matchWrapMargins(0, 0, 0, 14));

        /* Opt-in USB Plug-in Attach Handler Card */
        LinearLayout attachCard = makeCard();
        attachCard.addView(makeAttachToggleRow(attachEnabled));
        contentCol.addView(attachCard, matchWrapMargins(0, 0, 0, 14));

        /* Connected USB Devices Card */
        LinearLayout devicesCard = makeCard();
        LinearLayout devHdr = new LinearLayout(this);
        devHdr.setOrientation(LinearLayout.HORIZONTAL);
        devHdr.setGravity(Gravity.CENTER_VERTICAL);
        devHdr.setPadding(dp(16), dp(14), dp(14), dp(12));

        LinearLayout devTitleCol = new LinearLayout(this);
        devTitleCol.setOrientation(LinearLayout.VERTICAL);
        devTitleCol.addView(makeText(
            getString(R.string.devices_title), 15f, textPrimary, Typeface.DEFAULT_BOLD));
        devTitleCol.addView(makeText(
            getString(R.string.devices_count_fmt, devices.size()), 12.5f, textSecondary, Typeface.DEFAULT));
        devHdr.addView(devTitleCol, new LinearLayout.LayoutParams(
            0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        TextView refreshBtn = makeCompactButton(
            getString(R.string.devices_refresh), mutedBg, textPrimary, this::renderStatus);
        devHdr.addView(refreshBtn);
        devicesCard.addView(devHdr);
        devicesCard.addView(makeDivider());

        if (devices.isEmpty()) {
            TextView emptyTv = makeText(
                getString(R.string.devices_empty), 13f, textSecondary, Typeface.DEFAULT);
            emptyTv.setLineSpacing(dp(2), 1f);
            emptyTv.setPadding(dp(16), dp(14), dp(16), dp(16));
            devicesCard.addView(emptyTv);
        } else {
            for (int i = 0; i < devices.size(); i++) {
                if (i > 0) devicesCard.addView(makeDivider());
                devicesCard.addView(makeDeviceRow(devices.get(i)));
            }
        }
        contentCol.addView(devicesCard, matchWrapMargins(0, 0, 0, 14));

        if (hostVerified) {
            contentCol.addView(makeButton(
                getString(R.string.btn_open_oronix), accentSoft, accentText, this::openOronix),
                matchWrapMargins(0, 0, 0, 14));
        }

        /* Security & Isolation Guarantees Card */
        LinearLayout privacyCard = makeCard();
        privacyCard.setPadding(dp(16), dp(14), dp(16), dp(14));
        privacyCard.addView(makeText(
            getString(R.string.privacy_title), 14.5f, textPrimary, Typeface.DEFAULT_BOLD));
        TextView pBody = makeText(
            getString(R.string.privacy_body), 13f, textSecondary, Typeface.DEFAULT);
        pBody.setLineSpacing(dp(3), 1f);
        pBody.setPadding(0, dp(8), 0, 0);
        privacyCard.addView(pBody);
        contentCol.addView(privacyCard, matchWrapMargins(0, 0, 0, 0));
    }

    private View makeAttachToggleRow(boolean enabled) {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.VERTICAL);
        row.setPadding(dp(16), dp(14), dp(16), dp(14));
        GradientDrawable mask = roundRect(Color.WHITE, 16);
        row.setBackground(new RippleDrawable(
            ColorStateList.valueOf(rippleColor), null, mask));
        row.setClickable(true);
        row.setFocusable(true);
        row.setOnClickListener(v -> {
            UsbBridgeHub.getInstance().setAttachHandlerEnabled(this, !enabled);
            renderStatus();
        });

        LinearLayout header = new LinearLayout(this);
        header.setOrientation(LinearLayout.HORIZONTAL);
        header.setGravity(Gravity.CENTER_VERTICAL);

        TextView titleTv = makeText(
            getString(R.string.attach_handler_title), 15f, textPrimary, Typeface.DEFAULT_BOLD);
        header.addView(titleTv, new LinearLayout.LayoutParams(
            0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        TextView pill = makeText(
            getString(enabled ? R.string.attach_handler_on : R.string.attach_handler_off),
            12f,
            enabled ? greenFg : textSecondary,
            Typeface.DEFAULT_BOLD);
        pill.setBackground(roundRect(enabled ? greenBg : mutedBg, 999));
        pill.setPadding(dp(10), dp(4), dp(10), dp(4));
        header.addView(pill);

        row.addView(header);

        TextView subTv = makeText(
            getString(R.string.attach_handler_sub), 12.5f, textSecondary, Typeface.DEFAULT);
        subTv.setLineSpacing(dp(2), 1f);
        subTv.setPadding(0, dp(6), 0, 0);
        row.addView(subTv);
        return row;
    }

    private View makeDeviceRow(UsbBridgeLogic.UsbDeviceInfo dev) {
        LinearLayout col = new LinearLayout(this);
        col.setOrientation(LinearLayout.VERTICAL);
        col.setPadding(dp(16), dp(12), dp(16), dp(12));

        LinearLayout top = new LinearLayout(this);
        top.setOrientation(LinearLayout.HORIZONTAL);
        top.setGravity(Gravity.CENTER_VERTICAL);

        TextView nameTv = makeText(dev.displayLabel(), 14f, textPrimary, Typeface.DEFAULT_BOLD);
        top.addView(nameTv, new LinearLayout.LayoutParams(
            0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        TextView badge = makeText(
            getString(dev.hasPermission ? R.string.device_authorized : R.string.device_needs_perm),
            11.5f,
            dev.hasPermission ? greenFg : amberFg,
            Typeface.DEFAULT_BOLD);
        badge.setBackground(roundRect(dev.hasPermission ? greenBg : amberBg, 999));
        badge.setPadding(dp(9), dp(3), dp(9), dp(3));
        top.addView(badge);
        col.addView(top);

        TextView pathTv = makeText(
            dev.devicePath() + "  ·  " + dev.vidPidHex(),
            12.5f, accentText, Typeface.MONOSPACE);
        pathTv.setPadding(0, dp(4), 0, 0);
        col.addView(pathTv);

        TextView metaTv = makeText(
            getString(
                R.string.device_meta_fmt,
                dev.sysfsNodeName(),
                UsbBridgeLogic.formatHex8(dev.deviceClass),
                dev.interfaceCount),
            12f, textSecondary, Typeface.DEFAULT);
        metaTv.setPadding(0, dp(2), 0, 0);
        col.addView(metaTv);

        if (!dev.serial.isEmpty()) {
            TextView serTv = makeText(
                getString(R.string.device_serial_fmt, dev.serial),
                12f, textSecondary, Typeface.MONOSPACE);
            serTv.setPadding(0, dp(2), 0, 0);
            col.addView(serTv);
        }

        if (!dev.hasPermission) {
            LinearLayout actionRow = new LinearLayout(this);
            actionRow.setOrientation(LinearLayout.HORIZONTAL);
            actionRow.setPadding(0, dp(8), 0, 0);
            TextView authBtn = makeCompactButton(
                getString(R.string.device_authorize_btn), accent, Color.WHITE, () -> {
                    int res = UsbBridgeHub.getInstance().requestPermissionLocal(
                        this, dev.busNum, dev.devNum);
                    if (res == UsbBridgeLogic.PERM_GRANTED) {
                        Toast.makeText(this, R.string.msg_perm_already, Toast.LENGTH_SHORT).show();
                        renderStatus();
                    } else if (res == UsbBridgeLogic.PERM_PROMPT_SHOWN) {
                        Toast.makeText(this, R.string.msg_perm_requested, Toast.LENGTH_SHORT).show();
                    } else {
                        Toast.makeText(this, R.string.msg_perm_failed, Toast.LENGTH_SHORT).show();
                    }
                });
            actionRow.addView(authBtn);
            col.addView(actionRow);
        }

        return col;
    }

    private void openOronix() {
        try {
            Intent launch = getPackageManager().getLaunchIntentForPackage(UsbBridgeLogic.HOST_PACKAGE);
            if (launch != null) {
                launch.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
                startActivity(launch);
                return;
            }
        } catch (Throwable ignored) {}
        Toast.makeText(this, R.string.err_open_oronix, Toast.LENGTH_SHORT).show();
    }

    private LinearLayout makeCard() {
        LinearLayout card = new LinearLayout(this);
        card.setOrientation(LinearLayout.VERTICAL);
        GradientDrawable bg = roundRect(surfaceColor, 16);
        bg.setStroke(Math.max(1, dp(1)), strokeColor);
        card.setBackground(bg);
        return card;
    }

    private View makeStatusRow(String title, String subtitle, String badge, int badgeBg, int badgeFg) {
        LinearLayout col = new LinearLayout(this);
        col.setOrientation(LinearLayout.VERTICAL);
        col.setPadding(dp(16), dp(14), dp(16), dp(14));

        LinearLayout header = new LinearLayout(this);
        header.setOrientation(LinearLayout.HORIZONTAL);
        header.setGravity(Gravity.CENTER_VERTICAL);

        TextView titleTv = makeText(title, 15f, textPrimary, Typeface.DEFAULT_BOLD);
        header.addView(titleTv, new LinearLayout.LayoutParams(
            0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        TextView pill = makeText(badge, 12f, badgeFg, Typeface.DEFAULT_BOLD);
        pill.setBackground(roundRect(badgeBg, 999));
        pill.setPadding(dp(10), dp(4), dp(10), dp(4));
        header.addView(pill);

        col.addView(header);

        TextView subTv = makeText(subtitle, 13f, textSecondary, Typeface.DEFAULT);
        subTv.setLineSpacing(dp(2), 1f);
        subTv.setPadding(0, dp(6), 0, 0);
        col.addView(subTv);
        return col;
    }

    private View makePolicyOptionRow(int policyId, boolean selected, String title, String subtitle) {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.TOP);
        row.setPadding(dp(16), dp(12), dp(16), dp(12));
        GradientDrawable content = roundRect(selected ? accentSoft : Color.TRANSPARENT, 0);
        GradientDrawable mask = roundRect(Color.WHITE, 0);
        row.setBackground(new RippleDrawable(ColorStateList.valueOf(rippleColor), content, mask));
        row.setClickable(true);
        row.setFocusable(true);
        row.setOnClickListener(v -> {
            UsbBridgeHub.getInstance().setPolicy(this, policyId);
            renderStatus();
        });

        LinearLayout radioOuter = new LinearLayout(this);
        radioOuter.setGravity(Gravity.CENTER);
        GradientDrawable ring = new GradientDrawable();
        ring.setShape(GradientDrawable.OVAL);
        ring.setColor(Color.TRANSPARENT);
        ring.setStroke(dp(2), selected ? accent : textSecondary);
        radioOuter.setBackground(ring);
        if (selected) {
            View dot = new View(this);
            GradientDrawable dotBg = new GradientDrawable();
            dotBg.setShape(GradientDrawable.OVAL);
            dotBg.setColor(accent);
            dot.setBackground(dotBg);
            radioOuter.addView(dot, new LinearLayout.LayoutParams(dp(10), dp(10)));
        }
        LinearLayout.LayoutParams rlp = new LinearLayout.LayoutParams(dp(20), dp(20));
        rlp.setMargins(0, dp(2), dp(12), 0);
        row.addView(radioOuter, rlp);

        LinearLayout textCol = new LinearLayout(this);
        textCol.setOrientation(LinearLayout.VERTICAL);
        textCol.addView(makeText(
            title, 14f, selected ? accentText : textPrimary,
            selected ? Typeface.DEFAULT_BOLD : Typeface.DEFAULT));
        TextView subTv = makeText(subtitle, 12.5f, textSecondary, Typeface.DEFAULT);
        subTv.setLineSpacing(dp(2), 1f);
        subTv.setPadding(0, dp(3), 0, 0);
        textCol.addView(subTv);
        row.addView(textCol, new LinearLayout.LayoutParams(
            0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        return row;
    }

    private View makeDivider() {
        View v = new View(this);
        v.setBackgroundColor(strokeColor);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, Math.max(1, dp(1)));
        lp.setMarginStart(dp(16));
        v.setLayoutParams(lp);
        return v;
    }

    private TextView makeButton(String label, int bg, int fg, Runnable onClick) {
        TextView btn = makeText(label, 14.5f, fg, Typeface.DEFAULT_BOLD);
        btn.setGravity(Gravity.CENTER);
        btn.setMinimumHeight(dp(46));
        btn.setPadding(dp(16), dp(11), dp(16), dp(11));
        GradientDrawable content = roundRect(bg, 12);
        GradientDrawable mask = roundRect(Color.WHITE, 12);
        btn.setBackground(new RippleDrawable(ColorStateList.valueOf(rippleColor), content, mask));
        btn.setClickable(true);
        btn.setFocusable(true);
        btn.setOnClickListener(v -> {
            if (onClick != null) onClick.run();
        });
        return btn;
    }

    private TextView makeCompactButton(String label, int bg, int fg, Runnable onClick) {
        TextView btn = makeText(label, 12.5f, fg, Typeface.DEFAULT_BOLD);
        btn.setGravity(Gravity.CENTER);
        btn.setPadding(dp(12), dp(7), dp(12), dp(7));
        GradientDrawable content = roundRect(bg, 10);
        GradientDrawable mask = roundRect(Color.WHITE, 10);
        btn.setBackground(new RippleDrawable(ColorStateList.valueOf(rippleColor), content, mask));
        btn.setClickable(true);
        btn.setFocusable(true);
        btn.setOnClickListener(v -> {
            if (onClick != null) onClick.run();
        });
        return btn;
    }

    private TextView makeText(String text, float sp, int color, Typeface tf) {
        TextView tv = new TextView(this);
        tv.setText(text);
        tv.setTextSize(TypedValue.COMPLEX_UNIT_SP, sp);
        tv.setTextColor(color);
        tv.setTypeface(tf);
        return tv;
    }

    private GradientDrawable roundRect(int color, int radiusDp) {
        GradientDrawable gd = new GradientDrawable();
        gd.setColor(color);
        gd.setCornerRadius(dp(radiusDp));
        return gd;
    }

    private LinearLayout.LayoutParams matchWrapMargins(int l, int t, int r, int b) {
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.setMargins(dp(l), dp(t), dp(r), dp(b));
        return lp;
    }

    private int dp(int v) {
        return Math.round(v * getResources().getDisplayMetrics().density);
    }
}
