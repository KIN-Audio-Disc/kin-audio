//! Prune the master down to the selected recordings (`cmd_prune`).

use std::path::Path;

use crate::rows::{self, Master};

use super::common::pad_right;
use super::selection::selection_ids;

// --------------------------------------------------------------------------
// prune
// --------------------------------------------------------------------------
/// Keep ONLY the selected recordings. Runs the twelve deletions in the Python
/// tool's order (with SQL's `NOT IN` NULL semantics), printing each non-zero
/// count. Returns the labels and counts.
pub fn prune_steps(master: &mut Master, keep: &[i64], dry_run: bool) -> Vec<(String, usize)> {
    let labels: [&str; 12] = [
        "release_track (unselected tracks)",
        "recording_credit",
        "recording_featuring",
        "recording_tag",
        "work_right (orphan works)",
        "recording",
        "work (now unreferenced)",
        "release (no tracks left)",
        "release_cover (unkept releases)",
        "tag (unreferenced)",
        "artist (unreferenced)",
        "asset (unreferenced)",
    ];
    let mut results: Vec<(String, usize)> = Vec::new();
    for (step, label) in labels.iter().enumerate() {
        let count = if dry_run {
            // Same steps, no writes: count what would be deleted by running the
            // same predicate on a scratch copy.
            let mut scratch = master.clone();
            step_delete(&mut scratch, step, keep)
        } else {
            step_delete(master, step, keep)
        };
        results.push(((*label).to_string(), count));
    }
    results
}

fn step_delete(master: &mut Master, step: usize, keep: &[i64]) -> usize {
    let keep_set: Vec<i64> = keep.to_vec();
    match step {
        0 => master.delete_where("release_track", |r| {
            matches!(rows::row_int(r, "recording_id"), Some(id) if !keep_set.contains(&id))
        }),
        1 => master.delete_where("recording_credit", |r| {
            matches!(rows::row_int(r, "recording_id"), Some(id) if !keep_set.contains(&id))
        }),
        2 => master.delete_where("recording_featuring", |r| {
            matches!(rows::row_int(r, "recording_id"), Some(id) if !keep_set.contains(&id))
        }),
        3 => master.delete_where("recording_tag", |r| {
            matches!(rows::row_int(r, "recording_id"), Some(id) if !keep_set.contains(&id))
        }),
        4 => {
            // DELETE FROM work_right WHERE work_id NOT IN
            //   (SELECT work_id FROM recording WHERE id IN (keep))
            let kept_work_ids: Vec<Option<i64>> = master
                .rows("recording")
                .iter()
                .filter(|r| matches!(rows::row_int(r, "id"), Some(id) if keep_set.contains(&id)))
                .map(|r| rows::row_int(r, "work_id"))
                .collect();
            if kept_work_ids.iter().any(|w| w.is_none()) {
                return 0; // NOT IN (subquery containing NULL) is never true
            }
            let ids: Vec<i64> = kept_work_ids.into_iter().flatten().collect();
            master.delete_where("work_right", |r| {
                matches!(rows::row_int(r, "work_id"), Some(w) if !ids.contains(&w))
            })
        }
        5 => master.delete_where("recording", |r| {
            matches!(rows::row_int(r, "id"), Some(id) if !keep_set.contains(&id))
        }),
        6 => {
            // DELETE FROM work WHERE id NOT IN (SELECT work_id FROM recording)
            let work_ids: Vec<Option<i64>> = master
                .rows("recording")
                .iter()
                .map(|r| rows::row_int(r, "work_id"))
                .collect();
            if work_ids.iter().any(|w| w.is_none()) {
                return 0;
            }
            let ids: Vec<i64> = work_ids.into_iter().flatten().collect();
            master.delete_where("work", |r| {
                matches!(rows::row_int(r, "id"), Some(id) if !ids.contains(&id))
            })
        }
        7 => {
            // DELETE FROM release WHERE id NOT IN (SELECT release_id FROM release_track)
            let release_ids: Vec<Option<i64>> = master
                .rows("release_track")
                .iter()
                .map(|r| rows::row_int(r, "release_id"))
                .collect();
            if release_ids.iter().any(|w| w.is_none()) {
                return 0;
            }
            let ids: Vec<i64> = release_ids.into_iter().flatten().collect();
            master.delete_where("release", |r| {
                matches!(rows::row_int(r, "id"), Some(id) if !ids.contains(&id))
            })
        }
        8 => {
            // DELETE FROM release_cover WHERE release_id NOT IN (SELECT id FROM release)
            let ids: Vec<i64> = master
                .rows("release")
                .iter()
                .filter_map(|r| rows::row_int(r, "id"))
                .collect();
            master.delete_where("release_cover", |r| {
                matches!(rows::row_int(r, "release_id"), Some(id) if !ids.contains(&id))
            })
        }
        9 => {
            // DELETE FROM tag WHERE name NOT IN (SELECT tag FROM recording_tag)
            let tags: Vec<Option<String>> = master
                .rows("recording_tag")
                .iter()
                .map(|r| rows::row_str(r, "tag"))
                .collect();
            if tags.iter().any(|t| t.is_none()) {
                return 0;
            }
            let names: Vec<String> = tags.into_iter().flatten().collect();
            master.delete_where("tag", |r| {
                matches!(rows::row_str(r, "name"), Some(name) if !names.contains(&name))
            })
        }
        10 => {
            // DELETE FROM artist WHERE id NOT IN
            //   (SELECT artist_id FROM recording WHERE artist_id IS NOT NULL)
            let ids: Vec<i64> = master
                .rows("recording")
                .iter()
                .filter_map(|r| rows::row_int(r, "artist_id"))
                .collect();
            master.delete_where("artist", |r| {
                matches!(rows::row_int(r, "id"), Some(id) if !ids.contains(&id))
            })
        }
        11 => {
            // DELETE FROM asset WHERE sha256 NOT IN (
            //   SELECT audio_sha256 FROM recording WHERE audio_sha256 IS NOT NULL
            //   UNION SELECT cover_sha256 FROM release_cover)
            let mut keep_shas: Vec<String> = master
                .rows("recording")
                .iter()
                .filter_map(|r| rows::row_str(r, "audio_sha256"))
                .collect();
            let covers: Vec<Option<String>> = master
                .rows("release_cover")
                .iter()
                .map(|r| rows::row_str(r, "cover_sha256"))
                .collect();
            if covers.iter().any(|c| c.is_none()) {
                return 0;
            }
            keep_shas.extend(covers.into_iter().flatten());
            master.delete_where("asset", |r| {
                matches!(rows::row_str(r, "sha256"), Some(sha) if !keep_shas.contains(&sha))
            })
        }
        _ => 0,
    }
}

/// `prune`: keep only the selected recordings and print the counts. Returns
/// the exit code.
pub fn cmd_prune(master: &mut Master, master_path: &Path, selection: &Path, dry_run: bool) -> i32 {
    let keep = match selection_ids(selection) {
        Ok(ids) => ids,
        Err(error) => {
            eprintln!("picauthor: {error}");
            return 1;
        }
    };
    let results = prune_steps(master, &keep, dry_run);
    for (label, count) in &results {
        if dry_run {
            println!("  would prune {}", pad_right(label, 34));
        } else if *count > 0 {
            println!("  pruned {} {} row(s)", pad_right(label, 34), count);
        }
    }
    if !dry_run {
        if let Err(error) = master.write_jsonl(master_path) {
            eprintln!("picauthor: {error}");
            return 1;
        }
    }
    let with_audio = master
        .rows("recording")
        .iter()
        .filter(|r| rows::row_truthy(r, "audio_sha256"))
        .count();
    println!(
        "picauthor: catalog is now {} release(s), {} recording(s), {} track row(s), {} with audio{}",
        master.count("release"),
        master.count("recording"),
        master.count("release_track"),
        with_audio,
        if dry_run { " (dry run)" } else { "" }
    );
    0
}
