//! Reims 原生显示管线。先提交完整的后置颜色表，再等待当前扫描输出的显示应答。
use super::*;

impl Native {
    pub fn open_display(width: u16, height: u16) -> Result<Self> {
        let mut dev = Self::open_with_features(
            width,
            height,
            RGFX_FEATURE_CB_SUBMITTED | RGFX_FEATURE_DISPLAY_COLOR,
        )?;
        dev.set_scanout()?;
        Ok(dev)
    }
    pub fn set_display_color(
        &mut self,
        transaction_id: u32,
        entries: &[RgfxColorEntry],
    ) -> Result<u64> {
        if transaction_id == 0
            || entries.len() == 1
            || entries.len() > RGFX_COLOR_MAX_ENTRIES as usize
            || entries.iter().any(|e| {
                e.w != 0
                    || [e.x, e.y, e.z]
                        .into_iter()
                        .any(|w| !(0.0..=1.0).contains(&f32::from_bits(w)))
            })
        {
            return Err("无效的后置颜色表".into());
        }
        let mut first = 0;
        loop {
            let end = entries.len().min(first + RGFX_COLOR_PART_ENTRIES as usize);
            let part = RgfxDisplayColor {
                transaction_id,
                stage: RGFX_COLOR_POST_GAMMA,
                entry_count: entries.len() as u32,
                first_entry: first as u32,
                part_entries: (end - first) as u32,
                ..Default::default()
            };
            let mut body = part.as_bytes()[16..].to_vec();
            body.extend_from_slice(entries[first..end].as_bytes());
            self.control_post(RGFX_CMD_DISPLAY_COLOR, &body)?;
            if end == entries.len() {
                break;
            }
            first = end;
        }
        let cmd = RgfxPresentSurface {
            transaction_id,
            flags: RGFX_PRESENT_KEEP,
            ..Default::default()
        };
        let reply = self.call(RGFX_CMD_PRESENT_SURFACE, &cmd.as_bytes()[16..])?;
        let done = RgfxComplete::read_from_bytes(&reply).map_err(|_| "显示事务回执异常")?;
        if done.header.r#type != RGFX_EVT_COMPLETE
            || done.header.seqno != self.control.seq
            || done.status != RGFX_STATUS_OK
        {
            return Err(format!("颜色事务未提交 {done:?}").into());
        }
        Ok(done.header.seqno)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn hardware_color() -> Result<()> {
        for (w, h) in [(128u16, 96u16), (2112, 1372)] {
            let mut dev = Native::open_display(w, h)?;
            let mut bgra = Vec::new();
            for i in 0..usize::from(w) * usize::from(h) {
                bgra.extend_from_slice(&[
                    (i % 256) as u8,
                    ((i >> 3) % 256) as u8,
                    ((i / 7) % 256) as u8,
                    255,
                ]);
            }
            dev.update(0, &bgra)?;
            for test in 0..4 {
                let table: Vec<_> = (0..if test == 3 { 0 } else { 1024 })
                    .map(|i| {
                        let k = i as f32 / 1023.0;
                        RgfxColorEntry {
                            x: match test {
                                1 => (1. - k).to_bits(),
                                2 => (k * k).to_bits(),
                                _ => k.to_bits(),
                            },
                            y: k.to_bits(),
                            z: if test == 1 || test == 2 {
                                0
                            } else {
                                k.to_bits()
                            },
                            w: 0,
                        }
                    })
                    .collect();
                let ack = dev.set_display_color(test + 1, &table)?;
                let output = dev.read_scanout()?;
                let mut expected = bgra.clone();
                if test == 1 || test == 2 {
                    for p in expected.as_chunks_mut::<4>().0 {
                        p[0] = 0;
                        p[2] = if test == 1 {
                            255 - p[2]
                        } else {
                            (f64::from(p[2]).powi(2) / 255.).round() as u8
                        };
                    }
                }
                let bad = output.iter().zip(&expected).filter(|(a, b)| a != b).count();

                let peak = output
                    .iter()
                    .zip(&expected)
                    .map(|(a, b)| a.abs_diff(*b))
                    .max()
                    .unwrap();
                println!(
                    "DISPLAY_COLOR width={w} height={h} step={test} ack={ack} bytes={} mismatches={bad} peak={peak}",
                    bgra.len()
                );
                for (i, (actual, reference)) in output.iter().zip(&expected).enumerate() {
                    let limit = u8::from(test == 2 && i % 4 == 2);
                    assert!(
                        actual.abs_diff(*reference) <= limit,
                        "颜色结果超差 step={test} byte={i}"
                    );
                }
            }
        }
        Ok(())
    }
}
