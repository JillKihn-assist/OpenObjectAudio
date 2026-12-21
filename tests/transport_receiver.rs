// SPDX-License-Identifier: Apache-2.0
// Built only by transport_receiver.py next to the three pinned upstream modules.
#[allow(dead_code)]
mod burst;
#[allow(dead_code)]
mod dts_spdif;
#[allow(dead_code)]
mod parser;

use std::io::{self, Read, Write};

fn main() -> io::Result<()> {
    let wire_payload = std::env::args().nth(1).as_deref() == Some("--wire-payload");
    let mut receiver = parser::SpdifParser::new();
    let mut input = io::stdin().lock();
    let mut output = io::stdout().lock();
    // Split the opening preamble, then cross carrier words and periods.
    let mut buffer = [0; 1021];
    input.read_exact(&mut buffer[..3])?;
    receiver.push_bytes(&buffer[..3]);
    loop {
        let n = input.read(&mut buffer)?;
        if n == 0 {
            return Ok(());
        }
        receiver.push_bytes(&buffer[..n]);
        while let Some(packet) = receiver.get_next_packet() {
            assert_eq!(packet.data_type, dts_spdif::DTSHD_DATA_TYPE);
            let payload;
            let bytes = if wire_payload {
                // Keep Omniphony's original bytes and Pa for the profile 1 timing probe.
                packet.payload.as_slice()
            } else {
                payload = dts_spdif::normalise_payload(&packet.payload);
                dts_spdif::unwrap_hd_payload(&payload).expect("missing Type IV wrapper")
            };
            output.write_all(&packet.start_byte.to_le_bytes())?;
            output.write_all(&(bytes.len() as u32).to_le_bytes())?;
            output.write_all(bytes)?;
        }
    }
}
