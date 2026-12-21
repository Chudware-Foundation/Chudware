# nx_fixtures — Siemens NX part and assembly fixtures

Three minimal NX `.prt` files cut from the NIST Manufacturing Technology Center (MTC) box
assembly, NX version. NIST publishes it as a work of the US government, so it is in the
public domain (<https://www.nist.gov/open/license>). Source:
<https://www.nist.gov/system/files/documents/noindex/2025/09/04/NIST-MTC-Assembly.zip>, folder `NX`.

| File | Holds | Checks |
|------|-------|--------|
| `NIST mtc crada polycarb.prt` | the Parasolid text header, the partition transmit and NX's feature records (lead bytes and type name of each) | a part whose solid lives in the partition; NX's face records and feature types for recognition, which rebuilds it as Extrude 1, Simple Hole 1 and Chamfer 1 |
| `90591A141 HEX NUT.prt` | the header and a part transmit | a part read from its own transmit |
| `legacy two bodies.prt` | an OLE2 compound file with the text header and the hex nut's and the flat-head screw's part transmits, stored uncompressed | a Unigraphics / NX 1-7 part: OLE2 container, stored transmits, every body a part transmit of its own |
| `NIST mtc crada assembly.prt` | the external-reference stream and the 36 placement frames | an assembly: the hex nut and polycarb are found beside it (11 bodies), the other 6 parts are reported missing |

Each fixture but the legacy one is a valid `SPLMSSTR` container holding only the streams the
reader uses, copied byte for byte from the NIST file, so the folder stays small. The legacy one
carries the same NIST transmits, inflated, in the older layout. Rebuild them from the NIST
download with:

```
node corpora/nx_fixtures/build_fixtures.js "<NIST-MTC-Assembly>/NX"
```

Consumers: core ctest `nx_import` (`core/tests/test_nx_import.cpp`), which reads them through
`extern/sldprt/chudware_driver.js` and skips the geometry cases when no JavaScript runtime
(node, bun or omp) is found.
`services/mcp/test_recon_nx.py` (suite `formats`) runs feature recognition on the polycarb part
and checks the rebuilt tree against the imported solid.
