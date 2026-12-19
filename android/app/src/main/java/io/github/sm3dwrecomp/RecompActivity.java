package io.github.sm3dwrecomp;

import java.io.ByteArrayOutputStream;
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
