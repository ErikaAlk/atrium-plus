use rayon::prelude::*;
mod analysis;

type ReadRange = extern "C" fn(usize, usize, usize);

// 每个工作线程只处理自己的条目区间，返回前等待全部读取完成。
#[no_mangle]
pub extern "C" fn finder_read_metadata(context: usize, count: usize, read: ReadRange) {
    if count < 64 {
        read(context, 0, count);
        return;
    }
    let concurrency = rayon::current_num_threads().min(8);
    let chunk = count.div_ceil(concurrency);
    (0..count.div_ceil(chunk)).into_par_iter().for_each(|i| {
        let start = i * chunk;
        read(context, start, (start + chunk).min(count));
    });
}
