# Security policy

## Reporting a vulnerability

Report security issues privately to the maintainers through the repository's
private security advisory feature once the public repository exists. Do not
open a public issue for a vulnerability, a leaked credential or a personal
path.

## Test-only key material

Several unit tests contain PEM private-key headers under
`core/libs/prx/libSceLibreSsl*/tests/` and `core/libs/tests/`
(`PemKeys.cpp`, `X509Sign.cpp`, `X509StoreLoadLocations.cpp`,
`TlsEngine.cpp`, `GuestLibreSslPemPrivateKey.cpp`, `GuestLibreSslSslIo.cpp`,
`GuestSandboxCertificates.cpp`, `SslCertificateFixture.hpp`).

These are **test-only keys, not credentials**. They were generated solely to
exercise PEM, X.509 and TLS parsing in the test suite. They are not used by
AnyKyty at runtime, do not identify this project, and must not be reused for
any real service. Do not report them as leaked secrets.

If a real credential is ever found in the tree or in history, treat it as a
security incident: rotate the credential first, then remove it from the
public history through the sync workflow.
