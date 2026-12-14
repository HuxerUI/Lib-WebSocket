package org.huxerui.lib.websocket;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertTrue;
import static org.junit.Assert.fail;

import org.huxerui.PlatformPayload;
import org.junit.Test;

import java.io.IOException;
import java.net.InetSocketAddress;
import java.net.Proxy;
import java.net.ProxySelector;
import java.net.SocketAddress;
import java.net.URI;
import java.security.GeneralSecurityException;
import java.util.Collections;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

public final class WebSocketPlatformModuleTest {

    @Test
    public void verifyServerChainRejectsEmptyChain() {
        Map<String, PlatformPayload> args = new HashMap<>();
        args.put("host", PlatformPayload.string("example.com"));
        args.put("chain", PlatformPayload.list(Collections.emptyList()));
        try {
            WebSocketPlatformModule.verifyServerChain(PlatformPayload.object(args));
            fail("Expected GeneralSecurityException for empty certificate chain.");
        } catch (GeneralSecurityException expected) {
            assertTrue(expected.getMessage().contains("Empty"));
        }
    }

    @Test
    public void verifyServerChainRejectsMalformedCertificate() {
        Map<String, PlatformPayload> args = new HashMap<>();
        args.put("host", PlatformPayload.string("example.com"));
        args.put("chain", PlatformPayload.list(Collections.singletonList(
                PlatformPayload.bytes(new byte[] {0x01, 0x02, 0x03}))));
        try {
            WebSocketPlatformModule.verifyServerChain(PlatformPayload.object(args));
            fail("Expected GeneralSecurityException for invalid DER certificate bytes.");
        } catch (GeneralSecurityException expected) {
            assertTrue(expected != null);
        }
    }

    @Test
    public void resolveSystemProxyReturnsConfiguredHttpProxy() {
        ProxySelector previous = ProxySelector.getDefault();
        try {
            ProxySelector.setDefault(new ProxySelector() {
                @Override
                public List<Proxy> select(URI uri) {
                    return Collections.singletonList(
                            new Proxy(Proxy.Type.HTTP, InetSocketAddress.createUnresolved("proxy.internal", 8080)));
                }

                @Override
                public void connectFailed(URI uri, SocketAddress sa, IOException ioe) {}
            });

            Map<String, PlatformPayload> args = new HashMap<>();
            args.put("url", PlatformPayload.string("https://echo.example.com/ws"));
            PlatformPayload result = WebSocketPlatformModule.resolveSystemProxy(PlatformPayload.object(args));
            assertEquals("proxy.internal", result.requireField("host").requireString());
            assertEquals(8080L, result.requireField("port").requireInt64());
        } finally {
            ProxySelector.setDefault(previous);
        }
    }

    @Test
    public void resolveSystemProxyReturnsNullForDirectRoute() {
        ProxySelector previous = ProxySelector.getDefault();
        try {
            ProxySelector.setDefault(new ProxySelector() {
                @Override
                public List<Proxy> select(URI uri) {
                    return Collections.singletonList(Proxy.NO_PROXY);
                }

                @Override
                public void connectFailed(URI uri, SocketAddress sa, IOException ioe) {}
            });

            Map<String, PlatformPayload> args = new HashMap<>();
            args.put("url", PlatformPayload.string("https://echo.example.com/ws"));
            PlatformPayload result = WebSocketPlatformModule.resolveSystemProxy(PlatformPayload.object(args));
            assertTrue(result.isNull());
        } finally {
            ProxySelector.setDefault(previous);
        }
    }
}
