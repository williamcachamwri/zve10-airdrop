"""Create a local, self-signed P-256 TLS identity. Never publish the output."""
from datetime import datetime, timedelta, timezone
from pathlib import Path
import os
from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec


def generate():
    target = Path(__file__).with_name("client_cert.h")
    key = ec.generate_private_key(ec.SECP256R1())
    subject = x509.Name([x509.NameAttribute(x509.NameOID.COMMON_NAME, "Sony ZV-E10")])
    now = datetime.now(timezone.utc)
    cert = (x509.CertificateBuilder()
            .subject_name(subject).issuer_name(subject)
            .public_key(key.public_key()).serial_number(x509.random_serial_number())
            .not_valid_before(now - timedelta(days=1))
            .not_valid_after(now + timedelta(days=365))
            .sign(key, hashes.SHA256()))
    values = {
        "ZVE10_CERT_DER": cert.public_bytes(serialization.Encoding.DER),
        "ZVE10_EC_PRIV_KEY": key.private_numbers().private_value.to_bytes(32, "big"),
    }
    with open(target, "x", encoding="ascii",
              opener=lambda path, flags: os.open(path, flags, 0o600)) as header:
        print("#pragma once", file=header)
        for name, data in values.items():
            print("static const unsigned char", name, "[] = {", file=header)
            for i in range(0, len(data), 12):
                print("  " + ", ".join(f"0x{v:02x}" for v in data[i:i+12]) + ",", file=header)
            print("};", file=header)


if __name__ == "__main__":
    generate()
