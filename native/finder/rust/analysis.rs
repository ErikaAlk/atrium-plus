use rayon::prelude::*;
use sha2::{Digest, Sha256};
use std::collections::BTreeMap;
use std::ffi::OsString;
use std::fs::File;
use std::io::{self, Read};
use std::os::windows::ffi::OsStringExt;
use std::os::windows::fs::MetadataExt;
use std::path::{Path, PathBuf};
use walkdir::WalkDir;

type Emit = extern "C" fn(usize, *const u16, usize);
type Cancelled = extern "C" fn(usize) -> bool;
struct Report {
    context: usize,
    emit: Emit,
    cancelled: Cancelled,
}
impl Report {
    fn check(&self) -> io::Result<()> {
        if (self.cancelled)(self.context) { return Err(io::ErrorKind::Interrupted.into()); }
        Ok(())
    }
    fn line(&self, text: String) {
        let wide: Vec<u16> = text.encode_utf16().collect();
        (self.emit)(self.context, wide.as_ptr(), wide.len());
    }
    fn hash(&self, path: &Path) -> io::Result<[u8; 32]> {
        Ok(self.digest::<Sha256>(path)?.into())
    }
    fn digest<D: Digest>(&self, path: &Path) -> io::Result<sha2::digest::Output<D>> {
        let mut file = File::open(path)?;
        let mut hash = D::new();
        let mut buffer = vec![0; 128 * 1024];
        loop {
            self.check()?;
            let n = file.read(&mut buffer)?;
            if n == 0 { return Ok(hash.finalize()); }
            hash.update(&buffer[..n]);
        }
    }
    fn scan(&self, root: &Path) -> io::Result<BTreeMap<PathBuf, Option<u64>>> {
        let mut files = BTreeMap::new();
        let mut entries = WalkDir::new(root).follow_links(false).follow_root_links(false).into_iter();
        while let Some(entry) = entries.next() {
            self.check()?;
            let entry = entry?;
            let metadata = entry.metadata()?;
            if metadata.file_attributes() & 0x400 != 0 {
                self.line(format!("已跳过重解析点\t{}", entry.path().display()));
                if entry.file_type().is_dir() { entries.skip_current_dir(); }
                continue;
            }
            if entry.depth() > 0 {
                files.insert(entry.path().strip_prefix(root).unwrap().to_owned(),
                    metadata.is_file().then_some(metadata.len()));
            }
        }
        Ok(files)
    }
    fn run(&self, mode: u32, root: &Path, other: &Path) -> io::Result<()> {
        if (3..=8).contains(&mode) {
            let digest = match mode {
                3 => self.digest::<Sha256>(root)?.to_vec(),
                4 => self.digest::<md5::Md5>(root)?.to_vec(),
                5 => self.digest::<sha1::Sha1>(root)?.to_vec(),
                6 => self.digest::<sha2::Sha224>(root)?.to_vec(),
                7 => self.digest::<sha2::Sha384>(root)?.to_vec(),
                _ => self.digest::<sha2::Sha512>(root)?.to_vec(),
            };
            self.line(digest.iter().map(|byte| format!("{byte:02x}")).collect());
            return Ok(());
        }
        if mode == 9 {
            let (left, right) = rayon::join(|| self.hash(root), || self.hash(other));
            self.line(if left? == right? { "文件内容一致" } else { "文件内容不同" }.to_owned());
            return Ok(());
        }
        if mode != 1 && mode != 2 { return Err(io::ErrorKind::InvalidInput.into()); }
        let files = self.scan(root)?;
        match mode {
            1 => {
                let mut by_size = BTreeMap::<u64, Vec<PathBuf>>::new();
                for (path, size) in files {
                    if let Some(size) = size { by_size.entry(size).or_default().push(path); }
                }
                for (size, paths) in by_size.into_iter().filter(|(_, paths)| paths.len() > 1) {
                    let hashes: io::Result<Vec<_>> = paths.par_iter().map(|path| Ok((self.hash(&root.join(path))?, path))).collect();
                    let mut groups = BTreeMap::<_, Vec<_>>::new();
                    for (hash, path) in hashes? { groups.entry(hash).or_default().push(path); }
                    for paths in groups.values().filter(|paths| paths.len() > 1) {
                        self.line(format!("{} 个相同文件，每个 {size} 字节", paths.len()));
                        for path in paths { self.line(format!("    {}", path.display())); }
                    }
                }
            }
            2 => {
                let mut remaining = self.scan(other)?;
                for (path, size) in files {
                    self.check()?;
                    let status = match remaining.remove(&path) {
                        None => "仅左侧",
                        Some(n) if n.is_some() != size.is_some() => "类型不同",
                        Some(None) => continue,
                        Some(n) if n != size => "大小不同",
                        _ if self.hash(&root.join(&path))? != self.hash(&other.join(&path))? => "内容不同",
                        _ => continue,
                    };
                    self.line(format!("{status}\t{}", path.display()));
                }
                for path in remaining.keys() { self.line(format!("仅右侧\t{}", path.display())); }
            }
            _ => return Err(io::ErrorKind::InvalidInput.into()),
        }
        Ok(())
    }
}

#[no_mangle]
pub unsafe extern "C" fn finder_analyze(mode: u32, path: *const u16, len: usize,
    other: *const u16, other_len: usize, context: usize, emit: Emit, cancelled: Cancelled) -> u32 {
    let root = PathBuf::from(OsString::from_wide(std::slice::from_raw_parts(path, len)));
    let second = PathBuf::from(OsString::from_wide(std::slice::from_raw_parts(other, other_len)));
    let report = Report { context, emit, cancelled };
    match report.run(mode, &root, &second) {
        Ok(()) => 0,
        Err(e) if e.kind() == io::ErrorKind::Interrupted => 1,
        Err(e) => { report.line(format!("读取失败：{e}")); 2 }
    }
}
