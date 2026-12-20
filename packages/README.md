# CVE Advisory Tracking

Machine-readable inputs for `tools/check/cvecheck.py` (no network in CI):

- `cve-components.tsv` — SBOM component version/feed mapping
- `cve-advisories.tsv` — reviewed advisory view (requires `# refreshed: YYYY-MM-DD` when empty)
- `cve-exceptions.tsv` — time-bounded accepted exceptions with owner and reason
