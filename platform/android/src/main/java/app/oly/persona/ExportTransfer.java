package app.oly.persona;

import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.URL;

// The user chooses one destination. Never enqueue a session cookie in DownloadManager.
final class ExportTransfer {
    private ExportTransfer() {}

    interface Destination {
        OutputStream open() throws IOException;
    }

    static boolean save(ServerOrigin server, String cookie, Destination destination) {
        try {
            URL endpoint = new URL(server.exportUrl());
            return transfer((HttpURLConnection) endpoint.openConnection(), cookie, destination);
        } catch (IOException | SecurityException error) {
            return false;
        }
    }

    static boolean transfer(HttpURLConnection request, String cookie, Destination destination) {
        try {
            if (cookie == null || cookie.isEmpty()) return false;
            request.setInstanceFollowRedirects(false);
            request.setUseCaches(false);
            request.setConnectTimeout(15_000);
            request.setReadTimeout(45_000);
            request.setRequestProperty("Cookie", cookie);
            request.setRequestProperty("Accept", "application/json");
            if (request.getResponseCode() != HttpURLConnection.HTTP_OK) return false;
            String type = request.getContentType();
            if (type == null || !"application/json".equalsIgnoreCase(type.split(";", 2)[0].trim())) return false;

            try (InputStream in = request.getInputStream(); OutputStream out = destination.open()) {
                if (out == null) return false;
                byte[] buffer = new byte[32 * 1024];
                int n;
                while ((n = in.read(buffer)) != -1) out.write(buffer, 0, n);
            }
            return true;
        } catch (IOException | SecurityException | IllegalArgumentException failed) {
            return false;
        } finally {
            request.disconnect();
        }
    }
}
