package org.huxerui.lib.websocket;

import android.content.Context;
import android.net.http.X509TrustManagerExtensions;
import android.os.Handler;
import android.os.Looper;

import org.huxerui.HuxerUIPlatformChannel;
import org.huxerui.HuxerUIPlatformModule;
import org.huxerui.PlatformPayload;

import java.io.ByteArrayInputStream;
import java.net.InetSocketAddress;
import java.net.Proxy;
import java.net.ProxySelector;
import java.net.SocketAddress;
import java.net.URI;
import java.security.GeneralSecurityException;
import java.security.KeyStore;
import java.security.cert.CertificateFactory;
import java.security.cert.X509Certificate;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.ArrayBlockingQueue;
import java.util.concurrent.FutureTask;
import java.util.concurrent.RejectedExecutionException;
import java.util.concurrent.ThreadPoolExecutor;
import java.util.concurrent.TimeUnit;
import javax.net.ssl.TrustManager;
import javax.net.ssl.TrustManagerFactory;
import javax.net.ssl.X509TrustManager;

public final class WebSocketPlatformModule implements HuxerUIPlatformModule.Factory {
    private static final ThreadPoolExecutor workers = new ThreadPoolExecutor(
            0, 4, 30, TimeUnit.SECONDS, new ArrayBlockingQueue<>(32));

    @Override
    public HuxerUIPlatformModule create(
            Context context, PlatformPayload options, HuxerUIPlatformChannel.Events events) {
        return new Session();
    }

    private static final class Session implements HuxerUIPlatformModule {
        private final Handler main = new Handler(Looper.getMainLooper());

        @Override
        public HuxerUIPlatformChannel.Cancellation invoke(
                String method, PlatformPayload arguments, HuxerUIPlatformChannel.Result result) {
            if ("verifyTls".equals(method)) {
                return runAsync(() -> {
                    try {
                        verifyServerChain(arguments);
                        main.post(() -> result.complete(PlatformPayload.nullValue()));
                    } catch (GeneralSecurityException | RuntimeException ex) {
                        final String msg = ex.getMessage() != null
                                ? ex.getMessage()
                                : "Android rejected the TLS server certificate chain.";
                        main.post(() -> result.fail("websocket/tls-trust", msg, PlatformPayload.nullValue()));
                    }
                }, result);
            }
            if ("resolveProxy".equals(method)) {
                return runAsync(() -> {
                    try {
                        PlatformPayload proxyPayload = resolveSystemProxy(arguments);
                        main.post(() -> result.complete(proxyPayload));
                    } catch (RuntimeException ex) {
                        main.post(() -> result.complete(PlatformPayload.nullValue()));
                    }
                }, result);
            }
            result.fail("websocket/unknown-method", "Unknown WebSocket platform method: " + method,
                    PlatformPayload.nullValue());
            return null;
        }

        private HuxerUIPlatformChannel.Cancellation runAsync(Runnable task, HuxerUIPlatformChannel.Result result) {
            try {
                FutureTask<Void> future = new FutureTask<>(task, null);
                workers.execute(future);
                return () -> {
                    future.cancel(true);
                    workers.remove(future);
                };
            } catch (RejectedExecutionException full) {
                result.fail("websocket/busy", "Too many WebSocket platform helper operations are pending.",
                        PlatformPayload.nullValue());
                return null;
            }
        }

        @Override
        public void dispose() {}
    }

    private static void verifyServerChain(PlatformPayload arguments) throws GeneralSecurityException {
        List<PlatformPayload> encoded = arguments.requireField("chain").elements();
        if (encoded.isEmpty()) {
            throw new GeneralSecurityException("Empty server certificate chain.");
        }
        CertificateFactory parser = CertificateFactory.getInstance("X.509");
        X509Certificate[] chain = new X509Certificate[encoded.size()];
        for (int index = 0; index < chain.length; ++index) {
            chain[index] = (X509Certificate) parser.generateCertificate(
                    new ByteArrayInputStream(encoded.get(index).requireBytes()));
        }
        String algorithm = chain[0].getPublicKey().getAlgorithm();
        String authType = "EC".equals(algorithm) ? "ECDSA" : algorithm;
        TrustManagerFactory factory = TrustManagerFactory.getInstance(TrustManagerFactory.getDefaultAlgorithm());
        factory.init((KeyStore) null);
        for (TrustManager manager : factory.getTrustManagers()) {
            if (manager instanceof X509TrustManager) {
                new X509TrustManagerExtensions((X509TrustManager) manager).checkServerTrusted(
                        chain, authType, arguments.requireField("host").requireString());
                return;
            }
        }
        throw new GeneralSecurityException("Android does not provide a default X.509 trust manager.");
    }

    private static PlatformPayload resolveSystemProxy(PlatformPayload arguments) {
        String url = arguments.requireField("url").requireString();
        ProxySelector selector = ProxySelector.getDefault();
        if (selector == null) {
            return PlatformPayload.nullValue();
        }
        URI uri = URI.create(url);
        List<Proxy> proxies = selector.select(uri);
        if (proxies == null) {
            return PlatformPayload.nullValue();
        }
        for (Proxy proxy : proxies) {
            if (proxy.type() == Proxy.Type.HTTP) {
                SocketAddress address = proxy.address();
                if (address instanceof InetSocketAddress) {
                    InetSocketAddress inet = (InetSocketAddress) address;
                    String host = inet.getHostString();
                    int port = inet.getPort();
                    if (host != null && !host.isEmpty() && port > 0 && port <= 65535) {
                        Map<String, PlatformPayload> out = new HashMap<>();
                        out.put("host", PlatformPayload.string(host));
                        out.put("port", PlatformPayload.int64(port));
                        return PlatformPayload.object(out);
                    }
                }
            }
        }
        return PlatformPayload.nullValue();
    }
}
