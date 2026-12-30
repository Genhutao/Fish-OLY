package app.oly.persona;

import static org.junit.Assert.*;
import org.junit.Test;

public class ServerOriginTest {
    @Test public void allowsSameOriginRoutes() {
        ServerOrigin server = new ServerOrigin("https://oly.example", false);
        assertEquals("https://oly.example/", server.home);
        assertEquals("https://oly.example/v1/auth/export", server.exportUrl());
        assertTrue(server.allows("https://OLY.EXAMPLE:443/#/chat?c=test"));
        assertTrue(server.allows("https://oly.example/v1/me"));
        assertTrue(server.allows("https://oly.example/assets/%E6%B5%8B%E8%AF%95.js"));
    }

    @Test public void blocksForeignNavigation() {
        ServerOrigin server = new ServerOrigin("https://oly.example", false);
        for (String target : new String[] {
                null, "http://oly.example/", "https://oly.example:8443/",
                "https://oly.example.org", "https://oly.example.abc/",
                "https://oly.example@outside.example/", "https://user@oly.example/",
                "https://outside.example\\@oly.example/", "https://%6fly.example/",
                "file:///etc/test", "javascript:void(0)", "intent://oly.example",
                "data:text/html,hello", "https://oly.example:/", "//oly.example/"
        }) assertFalse(target, server.allows(target));
    }

    @Test public void debugHttpIsLimitedToLoopback() {
        ServerOrigin server = new ServerOrigin("http://127.0.0.1:8787/", true);
        assertTrue(server.allows("http://127.0.0.1:8787/"));
        assertFalse(server.allows("http://127.0.0.1:9999/"));
        assertThrows(IllegalArgumentException.class,
                () -> new ServerOrigin("http://127.0.0.1:8787/", false));
        assertThrows(IllegalArgumentException.class,
                () -> new ServerOrigin("http://192.168.1.10/", true));
    }

    @Test public void rejectsInvalidConfig() {
        for (String target : new String[] {
                null, "", "https://u:p@oly.example", "https://oly.example?key=1",
                "https://oly.example/#/login", "https://oly.example:0/",
                "https://oly.example:65536/", "https://oly.example/path"
        }) assertThrows(IllegalArgumentException.class, () -> new ServerOrigin(target, false));
    }

    @Test public void onlyHttpsCanLeaveTheShell() {
        ServerOrigin server = new ServerOrigin("https://oly.example/", false);
        assertTrue(server.externalLink("https://pay.example/session?id=test"));
        assertFalse(server.externalLink("https://oly.example/#/chat"));
        assertFalse(server.externalLink("http://pay.example/"));
        assertFalse(server.externalLink("https://user:pass@pay.example/"));
        assertFalse(server.externalLink("intent://com.example"));
        assertFalse(server.externalLink("javascript:alert(1)"));
    }
}
