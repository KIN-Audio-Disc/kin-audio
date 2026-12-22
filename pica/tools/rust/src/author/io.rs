//! JSONL master export / import merge I/O.

use std::path::Path;

use crate::rows::Master;

/// `export` counts per table (for the CLI summary line).
pub fn export_master(master: &Master, out_path: &Path) -> Result<usize, String> {
    master.write_jsonl(out_path)?;
    Ok(master.total_rows())
}

/// `import`: merge the rows of `in_path` into `master` by primary key, in
/// dependency order, and write the merged master back to `master_path`.
/// Returns `(rows merged, per-table counts)`.
pub fn import_into(master: &mut Master, in_path: &Path) -> Result<Vec<(&'static str, usize)>, String> {
    let other = Master::load(in_path)?;
    Ok(master.merge(&other))
}
