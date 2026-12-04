//! A returning client resumes its TLS session however many other clients
//! connected since its last visit, on both protocol versions.
//!
//! The certificate is generated at test runtime (rcgen) and the client accepts
//! any certificate: these tests are about resumption, not trust chains.

use std::sync::Arc;
use std::time::Duration;

use rustls::client::danger::{HandshakeSignatureValid, ServerCertVerified, ServerCertVerifier};
use rustls::pki_types::{CertificateDer, ServerName, UnixTime};
use rustls::{ClientConfig, DigitallySignedStruct, HandshakeKind, SupportedProtocolVersion};
use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::net::{TcpListener, TcpStream};
use tokio::time::timeout;

use oxphp::config::TlsMinVersion;
use oxphp::server::tls::load_tls_config;

/// More than the 256 sessions rustls keeps in its server-side cache.
const OTHER_CLIENTS: usize = 300;

#[derive(Debug)]
struct AcceptAnyCert(rustls::crypto::CryptoProvider);

impl ServerCertVerifier for AcceptAnyCert {
    fn verify_server_cert(
        &self,
        _end_entity: &CertificateDer<'_>,
        _intermediates: &[CertificateDer<'_>],
        _server_name: &ServerName<'_>,
        _ocsp_response: &[u8],
        _now: UnixTime,
    ) -> Result<ServerCertVerified, rustls::Error> {
        Ok(ServerCertVerified::assertion())
    }

    fn verify_tls12_signature(
        &self,
        _message: &[u8],
        _cert: &CertificateDer<'_>,
        _dss: &DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, rustls::Error> {
        Ok(HandshakeSignatureValid::assertion())
    }

    fn verify_tls13_signature(
        &self,
        _message: &[u8],
        _cert: &CertificateDer<'_>,
        _dss: &DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, rustls::Error> {
        Ok(HandshakeSignatureValid::assertion())
    }

    fn supported_verify_schemes(&self) -> Vec<rustls::SignatureScheme> {
        self.0.signature_verification_algorithms.supported_schemes()
    }
}

/// A client with its own session store, so each one is a separate visitor.
fn client(version: &'static SupportedProtocolVersion) -> Arc<ClientConfig> {
    let provider = rustls::crypto::ring::default_provider();
    let verifier = Arc::new(AcceptAnyCert(provider.clone()));
    Arc::new(
        ClientConfig::builder_with_provider(Arc::new(provider))
            .with_protocol_versions(&[version])
            .unwrap()
            .dangerous()
            .with_custom_certificate_verifier(verifier)
            .with_no_client_auth(),
    )
}

/// Connect, read the response to its end — a TLS 1.3 client stores the tickets
/// it receives on the way — and say how the handshake went.
async fn visit(addr: std::net::SocketAddr, config: Arc<ClientConfig>) -> HandshakeKind {
    let connector = tokio_rustls::TlsConnector::from(config);
    let tcp = TcpStream::connect(addr).await.unwrap();
    let name = ServerName::try_from("localhost").unwrap();
    let mut tls = timeout(Duration::from_secs(5), connector.connect(name, tcp))
        .await
        .expect("handshake should not hang")
        .unwrap();
    let mut body = Vec::new();
    tls.read_to_end(&mut body).await.unwrap();
    assert_eq!(body, b"ok");
    tls.get_ref().1.handshake_kind().unwrap()
}

async fn returning_client_resumes(version: &'static SupportedProtocolVersion) {
    let dir = tempfile::tempdir().unwrap();
    let certified = rcgen::generate_simple_self_signed(vec!["localhost".to_string()]).unwrap();
    let cert_path = dir.path().join("cert.pem");
    let key_path = dir.path().join("key.pem");
    std::fs::write(&cert_path, certified.cert.pem()).unwrap();
    std::fs::write(&key_path, certified.key_pair.serialize_pem()).unwrap();
    let acceptor = load_tls_config(&cert_path, &key_path, TlsMinVersion::V12).unwrap();

    let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
    let addr = listener.local_addr().unwrap();
    tokio::spawn(async move {
        loop {
            let (stream, _) = listener.accept().await.unwrap();
            let acceptor = acceptor.clone();
            tokio::spawn(async move {
                let mut tls = acceptor.accept(stream).await.unwrap();
                tls.write_all(b"ok").await.unwrap();
                tls.shutdown().await.unwrap();
            });
        }
    });

    let returning = client(version);
    assert_eq!(visit(addr, returning.clone()).await, HandshakeKind::Full);
    for _ in 0..OTHER_CLIENTS {
        visit(addr, client(version)).await;
    }
    assert_eq!(visit(addr, returning).await, HandshakeKind::Resumed);
}

#[tokio::test]
async fn tls12_client_resumes_after_more_clients_than_the_session_cache_holds() {
    returning_client_resumes(&rustls::version::TLS12).await;
}

#[tokio::test]
async fn tls13_client_resumes_after_more_clients_than_the_session_cache_holds() {
    returning_client_resumes(&rustls::version::TLS13).await;
}
