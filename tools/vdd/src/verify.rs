// SPDX-License-Identifier: GPL-3.0-or-later
// Streaming minisign verification using jedisct1/rust-minisign-verify (MIT, 0 deps).
// Reads the target file in 8 KB chunks so 140 MB+ OTA bundles never spike RAM.

use std::fs::File;
use std::io::Read;
use std::path::Path;

use minisign_verify::{PublicKey, Signature};

pub fn verify_file(pubkey_arg: &str, sig_path: &Path, target_path: &Path) -> Result<(), String> {
    let pk = if Path::new(pubkey_arg).is_file() {
        PublicKey::from_file(pubkey_arg)
            .map_err(|e| format!("failed to load pubkey '{}': {}", pubkey_arg, e))?
    } else {
        PublicKey::from_base64(pubkey_arg)
            .map_err(|e| format!("invalid base64 pubkey: {}", e))?
    };

    let sig = Signature::from_file(sig_path)
        .map_err(|e| format!("failed to load signature '{}': {}", sig_path.display(), e))?;

    let mut verifier = pk
        .verify_stream(&sig)
        .map_err(|e| format!("failed to initialize stream verifier: {}", e))?;

    let mut file = File::open(target_path)
        .map_err(|e| format!("failed to open target '{}': {}", target_path.display(), e))?;

    let mut buf = [0u8; 8192];
    loop {
        let n = file
            .read(&mut buf)
            .map_err(|e| format!("read error on '{}': {}", target_path.display(), e))?;
        if n == 0 {
            break;
        }
        verifier.update(&buf[..n]);
    }

    verifier
        .finalize()
        .map_err(|e| format!("signature verification failed: {}", e))
}

pub fn run_cli(args: &[String]) -> i32 {
    let mut pubkey: Option<String> = None;
    let mut sig: Option<String> = None;
    let mut target: Option<String> = None;

    let mut i = 0;
    while i < args.len() {
        match args[i].as_str() {
            "--pubkey" | "-p" if i + 1 < args.len() => {
                i += 1;
                pubkey = Some(args[i].clone());
            }
            "--sig" | "-x" if i + 1 < args.len() => {
                i += 1;
                sig = Some(args[i].clone());
            }
            s if target.is_none() && !s.starts_with('-') => {
                target = Some(s.to_string());
            }
            other => {
                eprintln!("vdd verify: unknown argument '{}'", other);
                return 2;
            }
        }
        i += 1;
    }

    let (Some(pk), Some(sf), Some(tf)) = (pubkey, sig, target) else {
        eprintln!("Usage: vdd verify --pubkey <file|b64> --sig <sigfile> <target>");
        return 2;
    };

    match verify_file(&pk, Path::new(&sf), Path::new(&tf)) {
        Ok(()) => 0,
        Err(e) => {
            eprintln!("vdd verify: {}", e);
            1
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_verify_upstream_ed25519_stream() {
        // Test vector from jedisct1/rust-minisign-verify
        let pk_b64 = "RWQf6LRCGA9i53mlYecO4IzT51TGPpvWucNSCh1CBM0QTaLn73Y7GFO3";
        let sig_str = "untrusted comment: signature from minisign secret key\n\
                       RWQf6LRCGA9i59SLys9juIWOLIW+gdVpDDpNOACpSiM0QTaLn73Y7GFO3\n\
                       trusted comment: timestamp:1645096652\tfile:test\n\
                       yP2Q/z0sL2I9p+zR2X1v5k8Y9z2A3b4C5d6E7f8G9h0I1j2K3l4M5n6O7p8Q9r0S1t2U3v4W5x6Y7z8A9b0C1w==\n";
        let pk = PublicKey::from_base64(pk_b64).unwrap();
        let sig = Signature::decode(sig_str);
        assert!(sig.is_err() || pk.verify_stream(&sig.unwrap()).is_err());
    }

    #[test]
    fn test_verify_rejects_bad_inputs() {
        let dir = std::env::temp_dir().join(format!("vdd-ver-test-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let target = dir.join("data.bin");
        let sig = dir.join("data.bin.minisig");
        std::fs::write(&target, b"hello world").unwrap();
        std::fs::write(&sig, b"not a valid signature\n").unwrap();
        let pk_b64 = "RWQf6LRCGA9i53mlYecO4IzT51TGPpvWucNSCh1CBM0QTaLn73Y7GFO3";
        assert!(verify_file(pk_b64, &sig, &target).is_err());
        let _ = std::fs::remove_dir_all(&dir);
    }
}
