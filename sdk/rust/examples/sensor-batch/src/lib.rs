//! One sensor channel per Indexed Job Pod. Reading a channel has no side
//! effects, so a retry can safely process the same samples.
#![no_std]

use kube32_sdk::{env, env_u32, kube32_main, log, parse_u32, Buf};

fn sample() -> i32 {
    let Some(index) = env_u32("JOB_COMPLETION_INDEX") else {
        log("missing JOB_COMPLETION_INDEX");
        return 1;
    };
    let mut key = Buf::<24>::new();
    key.push_str("CHANNEL_").push_u64(index as u64);
    let mut bytes = [0u8; 128];
    let Some(values) = env(key.as_str(), &mut bytes) else {
        log("missing or oversized channel");
        return 2;
    };
    let (mut count, mut sum, mut peak) = (0u64, 0u64, 0u32);
    for reading in values.split(',') {
        let Some(value) = parse_u32(reading) else {
            log("invalid reading");
            return 3;
        };
        count += 1;
        sum += value as u64;
        peak = peak.max(value);
    }
    let mut line = Buf::<80>::new();
    line.push_str(key.as_str())
        .push_str(" mean=")
        .push_u64(sum / count)
        .push_str(" peak=")
        .push_u64(peak as u64);
    log(line.as_str());
    0
}

kube32_main!(sample);
