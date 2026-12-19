package io.github.sm3dwrecomp;

import android.app.Activity;
import android.content.ComponentName;
import android.content.Intent;
import android.net.Uri;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.net.HttpURLConnection;
import java.net.URL;

import org.libsdl.app.SDLActivity;

// SDL's activity, with the libraries the runtime (libmain.so, which holds SDL_main) needs loaded first
public class RecompActivity extends SDLActivity {
    @Override
    protected String[] getLibraries() {
        return new String[] {"c++_shared", "SDL3", "avutil", "swscale", "avcodec", "avformat", "main"};
    }

    // ---- called by runtime/nvn/vulkan/gpu_driver.c (java_call), with the start screen up
    // The driver package the file picker gave, unpacked into the app's folder: its folder's name, or "!" and why not
    public static String installDriver(String uri, String root) {
        final Uri u = uri.startsWith("/") ? Uri.fromFile(new File(uri)) : Uri.parse(uri);
        return GpuDrivers.install(getContext().getContentResolver(), u, new File(root));
    }

    // The app again, in a new process: a graphics driver is loaded once, as it starts
    public static String restart(String unused, String unused2) {
        final Activity a = (Activity) getContext();
        a.startActivity(Intent.makeRestartActivityTask(new ComponentName(a, RecompActivity.class)));
        Runtime.getRuntime().exit(0);
        return "";
    }

    // A page's body, for the check for a new version (runtime/update.c android_get, on its own thread): Android has no curl
    public static byte[] httpGet(String url) throws IOException {
        HttpURLConnection c = (HttpURLConnection) new URL(url).openConnection();
        try {
            c.setConnectTimeout(10000);
            c.setReadTimeout(20000);
            c.setRequestProperty("Accept", "application/vnd.github+json");
            c.setRequestProperty("User-Agent", "3DNewWorld-updater");
            int status = c.getResponseCode();
            if (status != HttpURLConnection.HTTP_OK) throw new IOException("HTTP " + status);
            try (InputStream in = c.getInputStream()) {
                ByteArrayOutputStream out = new ByteArrayOutputStream();
                byte[] b = new byte[16384];
                for (int n; (n = in.read(b)) > 0;) {
                    out.write(b, 0, n);
                    if (out.size() > 4 << 20) throw new IOException("too long a reply");
                }
                return out.toByteArray();
            }
        } finally {
            c.disconnect();
        }
    }
}
