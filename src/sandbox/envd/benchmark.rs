use std::path::PathBuf;
use std::time::Duration;

use anyhow::{ensure, Context, Result};
use envd::http_client::apis::files_api;

use super::EnvdInstance;
use crate::sandbox::{Executor, ProcessOpts};

const BUSYBOX: &str = "/agentenv/bin/busybox";
const PREPARE: &str = r#"
set -eu
trap '"$1" rm -f "$2"' EXIT
"$1" awk '/^MemAvailable:/ {ok = $2 > 780000} END {exit !ok}' /proc/meminfo
"$1" chmod 700 "$2"
"$2"
"#;

fn parse_receipt(stdout: &str) -> Result<(u64, u64, u64)> {
    let fields = stdout
        .split_whitespace()
        .map(str::parse::<u64>)
        .collect::<Result<Vec<_>, _>>()?;
    let [ns, rss_kib, faults] = fields.as_slice() else {
        anyhow::bail!("incomplete benchmark pre-touch receipt");
    };
    ensure!(
        *ns > 0 && *rss_kib >= 511 * 1024 && *faults >= 130000,
        "benchmark pre-touch below expected footprint"
    );
    Ok((*ns, *rss_kib, *faults))
}

impl EnvdInstance {
    /// Only upload the server-bundled static helper, before the proxy route opens.
    pub(crate) async fn benchmark_pretouch(&self, binary: PathBuf) -> Result<(u64, u64, u64)> {
        self.ensure_live()?;
        let path = format!("/tmp/.aenv-pretouch-{}", uuid::Uuid::new_v4());
        files_api::files_post(
            &self.config,
            Some(&path),
            Some("root"),
            None,
            None,
            Some(binary),
        )
        .await
        .context("upload benchmark pre-touch helper")?;
        let output = Executor::new(self.clone())
            .with_root_user()
            .run_command_with_opts(
                BUSYBOX,
                &["sh", "-c", PREPARE, "sh", BUSYBOX, &path],
                &ProcessOpts::default()
                    .with_cwd("/")
                    .with_timeout(Duration::from_secs(20)),
            )
            .await?;
        ensure!(
            output.exit_code == 0,
            "benchmark pre-touch failed (exit {}); check guest memory and executable /tmp",
            output.exit_code
        );
        parse_receipt(&output.stdout)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn benchmark_receipt_rejects_short_or_unverified_warmups() -> Result<()> {
        assert_eq!(parse_receipt("990 524288 131072\n")?, (990, 524288, 131072));
        for bad in [
            "",
            "1 1 131072",
            "99 524288 402",
            "0 524288 131072",
            "1 524288 131072 more",
        ] {
            assert!(parse_receipt(bad).is_err());
        }
        Ok(())
    }
}
