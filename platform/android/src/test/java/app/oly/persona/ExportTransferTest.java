package app.oly.persona;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.nio.charset.StandardCharsets;

import org.junit.Test;
import static org.junit.Assert.*;

public class ExportTransferTest {
    private static final class Response extends HttpURLConnection {
        int code = 200;
        boolean closed;
        String type = "application/json; charset=utf-8";
        byte[] content = "{\"name\":\"示例\"}".getBytes(StandardCharsets.UTF_8);

        Response() throws IOException { super(new URL("https://oly.example/v1/auth/export")); }
        @Override public boolean usingProxy() { return false; }
        @Override public void connect() {}
        @Override public void disconnect() { closed = true; }
        @Override public int getResponseCode() { return code; }
        @Override public String getContentType() { return type; }
        @Override public InputStream getInputStream() { return new ByteArrayInputStream(content); }
    }

    @Test public void streamsJsonToSelectedFile() throws IOException {
        Response response = new Response();
        ByteArrayOutputStream saved = new ByteArrayOutputStream();
        assertTrue(ExportTransfer.transfer(response, "sid=example", () -> saved));
        assertTrue(response.closed);
        assertFalse(response.getInstanceFollowRedirects());
        assertFalse(response.getUseCaches());
        assertEquals("sid=example", response.getRequestProperty("Cookie"));
        assertArrayEquals(response.content, saved.toByteArray());
    }

    @Test public void neverOpensDestinationForAnInvalidResponse() throws IOException {
        ExportTransfer.Destination unexpected = () -> { throw new AssertionError("opened unwanted file"); };
        assertFalse(ExportTransfer.transfer(new Response(), null, unexpected));
        for (int status : new int[]{204, 301, 302, 307, 401, 403, 500}) {
            Response response = new Response();
            response.code = status;
            assertFalse(ExportTransfer.transfer(response, "sid=example", unexpected));
            assertTrue(response.closed);
        }
        for (String type : new String[]{null, "text/html", "application/jsonp"}) {
            Response response = new Response();
            response.type = type;
            assertFalse(ExportTransfer.transfer(response, "sid=example", unexpected));
        }
    }

    @Test public void reportsUnavailableDestination() throws IOException {
        assertFalse(ExportTransfer.transfer(new Response(), "sid=example", () -> null));
        assertFalse(ExportTransfer.transfer(new Response(), "sid=example",
                () -> { throw new SecurityException("denied"); }));
    }
}
