# ETSI table inputs

The SDK records the components used in this build in
`share/OpenObjectAudio/licenses/manifest.json`. The standalone stream tools
store individual receipts in `share/OOAStreams/<component>/`. Each receipt
identifies the specification, source, input digest and generated table digests.

- `etsi` — ETSI TS 103 420 V1.2.1 (2018-10), Annex A.1 and clause 7.4.
  The JOC Huffman tables and QWIN prototype coefficients are derived from
  `ts_103420_tables.c`. © ETSI 2018 and © European Broadcasting Union 2018.
- `eac3-aht` — ETSI TS 102 366 V1.4.1 (2017-09), Annex E, Tables E.3.1
  through E.3.7. The optional adaptive hybrid transform vectors are extracted
  from the local standard. © ETSI 2017 and © European Broadcasting Union 2017.
- `isf` — ETSI TS 103 190-2 V1.2.1 (2018-02), clause 5.10.3 and Annex A.2.1.
  The ISF rendering matrices come from `ts_103190_tables_part2.c`. © ETSI 2018.
  The renderer also uses these AC-4 matrices for ISF components in E-AC-3
  and TrueHD object scenes.
- `dts-core` — ETSI TS 102 114 V1.6.1 (2019-08), Core and Express.
  © ETSI 2019 and © European Broadcasting Union 2019. The optional `vq`
  entry records separately measured data.
- `dts-ace` — ETSI TS 103 491 V1.2.1 (2019-05), chapter 10.
  © ETSI 2019 and © European Broadcasting Union 2019.
- `ac4-asf` and `ac4-ajoc` — ETSI TS 103 190-1 V1.4.1 (2025-07),
  ASF codebooks, noise, QWIN and decorrelator coefficients.
  © ETSI 2025 and © European Broadcasting Union 2025.
  A-JOC also uses the matrix codebooks from ETSI TS 103 190-2 V1.3.1
  (2025-07). © ETSI 2025.

The respective rights holders retain their rights in these materials.
OpenObjectAudio's Apache-2.0 licence covers its own code. Refer to the
[ETSI IPR Policy](https://portal.etsi.org/directives/54_ETSI_directives_dec_2026.pdf#page=53),
Annex 6, clauses 9.2 and 15(14), for the scope of software copyright licences,
the contributor exception and the separate treatment of patents.
