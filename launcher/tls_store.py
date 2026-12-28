"""HTTPS opening for the launcher's GitHub requests.

Issue #474: on Windows, Python's ``ssl.create_default_context()`` loads every certificate in the
Windows "CA" store as a trust anchor (with ``VERIFY_X509_PARTIAL_CHAIN``). An expired cached
intermediate certificate there makes GitHub's otherwise valid Let's Encrypt chain fail with
``CERTIFICATE_VERIFY_FAILED: certificate has expired``. This helper first uses the normal
stdlib behaviour, then retries once with a context built only from the Windows "ROOT" store (and
the standard OpenSSL paths), which avoids poisoned cached intermediates. If verification still
fails, it reports an actionable message about the Windows clock / root certificates.
"""
import ssl
import sys
import urllib.error
import urllib.request


class TlsError(urllib.error.URLError):
    """A certificate problem worded for the player (a URLError/OSError for callers)."""

    def __str__(self):
        return str(self.reason)


CERTIFICATE_HELP = (
    "Could not verify GitHub's HTTPS certificate (certificate has expired).\n\n"
    "Your Windows clock or certificate store may be out of date. Set the date and time "
    "automatically in Windows Settings, install the latest Windows updates, then try again. "
    "If a proxy or antivirus scans HTTPS connections, turn that off or trust its certificate."
)


def _error_text(error):
    texts = []
    seen = set()
    pending = [error]
    while pending:
        item = pending.pop()
        if item is None or id(item) in seen:
            continue
        seen.add(id(item))
        if isinstance(item, str):
            texts.append(item)
            continue
        texts.append(str(item))
        pending.append(getattr(item, "reason", None))
        for argument in getattr(item, "args", ()):
            if isinstance(argument, BaseException):
                pending.append(argument)
            elif isinstance(argument, str):
                texts.append(argument)
    return " ".join(texts).lower()


def is_certificate_expired(error):
    """True for an SSL error whose cause is an expired certificate."""
    return "certificate has expired" in _error_text(error)


def _root_store_certs(storename):
    for cert, encoding, trust in ssl.enum_certificates(storename):
        if encoding != "x509_asn":
            continue
        if trust is True or ssl.Purpose.SERVER_AUTH.oid in trust:
            yield cert


def root_store_context():
    """An SSL context that trusts only Windows ROOT anchors, not cached CA intermediates."""
    if sys.platform != "win32":
        return None
    try:
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
        context.verify_mode = ssl.CERT_REQUIRED
        context.check_hostname = True
        loaded = 0
        for storename in ("ROOT",):
            for cert in _root_store_certs(storename):
                try:
                    context.load_verify_locations(cadata=cert)
                    loaded += 1
                except ssl.SSLError:
                    continue
        context.set_default_verify_paths()
    except (AttributeError, OSError, ssl.SSLError):
        return None
    return context if loaded else None


def urlopen(request, timeout=None):
    """urlopen for HTTPS, retrying an expired-certificate failure with ROOT-only anchors."""
    try:
        return urllib.request.urlopen(request, timeout=timeout)
    except (urllib.error.URLError, ssl.SSLError, OSError) as error:
        if not is_certificate_expired(error):
            raise
        context = root_store_context()
        if context is not None:
            try:
                return urllib.request.urlopen(request, timeout=timeout, context=context)
            except (urllib.error.URLError, ssl.SSLError, OSError) as fallback_error:
                if not is_certificate_expired(fallback_error):
                    raise
        raise TlsError(CERTIFICATE_HELP) from error
