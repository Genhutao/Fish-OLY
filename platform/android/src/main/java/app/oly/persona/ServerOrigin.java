package app.oly.persona;

import java.net.URI;
import java.net.URISyntaxException;

/** The shell only trusts one deployment, including its scheme and effective port. */
final class ServerOrigin {
    private final URI origin;
    final String home;

    ServerOrigin(String configured, boolean debug) {
        origin = parse(configured);
        if (origin == null ||
                !("https".equals(origin.getScheme()) ||
                    (debug && "http".equals(origin.getScheme()) &&
                        ("127.0.0.1".equals(origin.getHost()) || "localhost".equals(origin.getHost())))) ||
                !(origin.getRawPath().isEmpty() || "/".equals(origin.getRawPath())) ||
                origin.getQuery() != null || origin.getFragment() != null) {
            throw new IllegalArgumentException("Invalid OLY origin");
        }
        home = origin.resolve("/").toASCIIString();
    }

    private static URI parse(String value) {
        if (value == null || value.indexOf('\\') >= 0) return null;
        try {
            URI uri = new URI(value).parseServerAuthority();
            String authority = uri.getRawAuthority();
            if (uri.getHost() == null || uri.getScheme() == null || uri.getRawUserInfo() != null ||
                    uri.getPort() == 0 || uri.getPort() > 65535 || authority.indexOf('%') >= 0 ||
                    authority.endsWith(":")) return null;
            return uri;
        } catch (URISyntaxException ignored) {
            return null;
        }
    }

    private static int port(URI uri) {
        if (uri.getPort() != -1) return uri.getPort();
        return "https".equalsIgnoreCase(uri.getScheme()) ? 443 : 80;
    }

    boolean allows(String candidate) {
        URI uri = parse(candidate);
        return uri != null && origin.getScheme().equalsIgnoreCase(uri.getScheme()) &&
                origin.getHost().equalsIgnoreCase(uri.getHost()) && port(origin) == port(uri);
    }

    boolean externalLink(String candidate) {
        URI uri = parse(candidate);
        return uri != null && "https".equals(uri.getScheme()) && !allows(candidate);
    }

    String exportUrl() {
        return home + "v1/auth/export";
    }
}
