package app.oly.persona;

import android.annotation.SuppressLint;
import android.app.Activity;
import android.content.ActivityNotFoundException;
import android.content.Context;
import android.content.Intent;
import android.graphics.Insets;
import android.net.Uri;
import android.net.http.SslError;
import android.os.Build;
import android.os.Bundle;
import android.view.View;
import android.view.WindowInsets;
import android.webkit.CookieManager;
import android.webkit.RenderProcessGoneDetail;
import android.webkit.SslErrorHandler;
import android.webkit.WebResourceError;
import android.webkit.WebResourceRequest;
import android.webkit.WebResourceResponse;
import android.webkit.WebSettings;
import android.webkit.WebView;
import android.webkit.WebViewClient;
import android.widget.FrameLayout;
import android.widget.TextView;
import android.widget.Toast;
import android.window.OnBackInvokedDispatcher;

public final class MainActivity extends Activity {
    private static final int EXPORT_JSON = 1;
    private final ServerOrigin server = new ServerOrigin(BuildConfig.SERVER_URL, BuildConfig.DEBUG);
    private FrameLayout container;
    private View overlay;
    private TextView status;
    private View retry;
    private WebView browser;
    private boolean failed;
    private final Runnable timeout = () -> {
        if (browser != null) {
            fail(offlineMessage());
            browser.stopLoading();
        }
    };

    @Override protected void onCreate(Bundle bundle) {
        super.onCreate(bundle);
        setContentView(R.layout.main);
        container = findViewById(R.id.browser);
        overlay = findViewById(R.id.overlay);
        status = findViewById(R.id.status);
        retry = findViewById(R.id.retry);
        retry.setOnClickListener(view -> connect());

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            getWindow().setDecorFitsSystemWindows(false);
            findViewById(android.R.id.content).setOnApplyWindowInsetsListener((view, insets) -> {
                Insets safe = insets.getInsets(WindowInsets.Type.systemBars() |
                        WindowInsets.Type.displayCutout() | WindowInsets.Type.ime());
                view.setPadding(safe.left, safe.top, safe.right, safe.bottom);
                return WindowInsets.CONSUMED;
            });
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            getOnBackInvokedDispatcher().registerOnBackInvokedCallback(
                    OnBackInvokedDispatcher.PRIORITY_DEFAULT, this::navigateBack);
        }
        connect();
    }

    @SuppressLint("SetJavaScriptEnabled")
    private void connect() {
        discardBrowser();
        failed = false;
        retry.setVisibility(View.GONE);
        status.setText(R.string.connecting);
        overlay.setVisibility(View.VISIBLE);
        try {
            browser = new WebView(this);
        } catch (RuntimeException unavailable) {
            fail(getString(R.string.webview_missing));
            return;
        }
        browser.setSaveEnabled(false);
        browser.setVisibility(View.INVISIBLE);
        browser.setBackgroundColor(0xFF101622);
        WebSettings settings = browser.getSettings();
        // The React frontend needs JavaScript. No Java object is exposed to it.
        settings.setJavaScriptEnabled(true);
        settings.setAllowFileAccess(false);
        settings.setAllowContentAccess(false);
        settings.setDomStorageEnabled(false);
        settings.setCacheMode(WebSettings.LOAD_NO_CACHE);
        settings.setMixedContentMode(WebSettings.MIXED_CONTENT_NEVER_ALLOW);
        settings.setJavaScriptCanOpenWindowsAutomatically(false);
        settings.setSupportMultipleWindows(false);
        settings.setSafeBrowsingEnabled(true);
        CookieManager.getInstance().setAcceptThirdPartyCookies(browser, false);
        browser.setWebViewClient(new SiteClient());
        browser.setDownloadListener((url, agent, disposition, type, length) -> {
            if (server.exportUrl().equals(url)) chooseExportFile();
        });
        container.addView(browser);
        overlay.postDelayed(timeout, 25_000);
        browser.loadUrl(server.home);
    }

    @SuppressWarnings("deprecation")
    private void chooseExportFile() {
        Intent picker = new Intent(Intent.ACTION_CREATE_DOCUMENT)
                .addCategory(Intent.CATEGORY_OPENABLE)
                .setType("application/json")
                .putExtra(Intent.EXTRA_TITLE, "oly-export.json");
        try {
            startActivityForResult(picker, EXPORT_JSON);
        } catch (ActivityNotFoundException | SecurityException unavailable) {
            Toast.makeText(this, R.string.export_failed, Toast.LENGTH_LONG).show();
        }
    }

    @Override protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        if (request != EXPORT_JSON || result != RESULT_OK || data == null) return;
        Uri destination = data.getData();
        if (destination == null || !"content".equals(destination.getScheme())) return;
        final Context app = getApplicationContext();
        final String endpoint = server.exportUrl();
        final String cookie = CookieManager.getInstance().getCookie(endpoint);
        new Thread(() -> {
            int message = ExportTransfer.save(server, cookie,
                    () -> app.getContentResolver().openOutputStream(destination, "wt"))
                    ? R.string.export_saved : R.string.export_failed;
            runOnUiThread(() -> Toast.makeText(app, message, Toast.LENGTH_LONG).show());
        }, "oly-export").start();
    }

    private String offlineMessage() {
        return getString(R.string.offline, server.home);
    }

    private void fail(String message) {
        failed = true;
        overlay.removeCallbacks(timeout);
        if (browser != null) browser.setVisibility(View.INVISIBLE);
        overlay.setVisibility(View.VISIBLE);
        status.setText(message);
        retry.setVisibility(View.VISIBLE);
    }

    private final class SiteClient extends WebViewClient {
        @Override public boolean shouldOverrideUrlLoading(WebView view, WebResourceRequest request) {
            String url = request.getUrl().toString();
            if (server.allows(url)) return false;
            if (request.isForMainFrame()) {
                if (request.hasGesture() && !request.isRedirect() && "GET".equals(request.getMethod())
                        && server.externalLink(url)) {
                    Intent intent = new Intent(Intent.ACTION_VIEW, request.getUrl())
                            .addCategory(Intent.CATEGORY_BROWSABLE);
                    try {
                        startActivity(intent);
                        return true;
                    } catch (ActivityNotFoundException | SecurityException ignored) {
                        // A managed device might not have a browser. Keep the user on OLY.
                    }
                }
                Toast.makeText(MainActivity.this, R.string.external_link, Toast.LENGTH_SHORT).show();
                if (overlay.getVisibility() == View.VISIBLE) fail(offlineMessage());
            }
            return true;
        }

        // shouldOverrideUrlLoading is not called for POST. Restrict resource loads as well.
        @Override public WebResourceResponse shouldInterceptRequest(WebView view, WebResourceRequest request) {
            if (server.allows(request.getUrl().toString())) return null;
            return new WebResourceResponse("text/plain", "UTF-8", 403, "Blocked", null, null);
        }

        @Override public void onReceivedError(WebView view, WebResourceRequest request, WebResourceError error) {
            if (view == browser && request.isForMainFrame() && !failed) fail(offlineMessage());
        }

        @Override public void onReceivedHttpError(WebView view, WebResourceRequest request, WebResourceResponse response) {
            if (view == browser && request.isForMainFrame()) fail(offlineMessage());
        }

        @Override public void onReceivedSslError(WebView view, SslErrorHandler handler, SslError error) {
            handler.cancel();
            if (view == browser) fail(getString(R.string.untrusted));
        }

        @Override public void onPageFinished(WebView view, String url) {
            if (view != browser || failed) return;
            if (!server.allows(url)) {
                fail(offlineMessage());
                return;
            }
            overlay.removeCallbacks(timeout);
            overlay.setVisibility(View.GONE);
            browser.setVisibility(View.VISIBLE);
        }

        @Override public boolean onRenderProcessGone(WebView view, RenderProcessGoneDetail detail) {
            if (view == browser) {
                discardBrowser();
                fail(offlineMessage());
            }
            return true;
        }
    }

    @Override protected void onPause() {
        if (browser != null) browser.onPause();
        super.onPause();
    }

    @Override protected void onResume() {
        super.onResume();
        if (browser != null) browser.onResume();
    }

    @SuppressWarnings("deprecation")
    @Override public void onBackPressed() {
        navigateBack();
    }

    private void navigateBack() {
        if (browser != null && !failed && browser.canGoBack()) browser.goBack();
        else finish();
    }

    private void discardBrowser() {
        overlay.removeCallbacks(timeout);
        if (browser == null) return;
        WebView old = browser;
        browser = null;
        container.removeView(old);
        old.destroy();
    }

    @Override protected void onDestroy() {
        discardBrowser();
        super.onDestroy();
    }
}
