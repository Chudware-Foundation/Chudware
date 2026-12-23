# Submitting 0.4.0 to the Microsoft Store

1. Take the MSIX (1.4.0.0) that belongs to the published v0.4.0. Its Store check, the update tests from 0.3.9, 0.3.10 and 0.3.11, and the comparison with the signed file list must have passed on that exact SHA-256.
2. Partner Center allows one submission at a time. If 0.3.10 is still in certification, it has to clear or be cancelled first. If 0.3.10 is through, skip 0.3.11 and go straight to 0.4.0.
3. Check in the package's AppxManifest: same identity and publisher as the live version, and only the `runFullTrust` capability.
4. Listing: `description.txt`, `whatsnew-0.4.0.txt`, `trailer-upload.mp4` with `../thumbnail.png` in place of the rover video. Add `screenshot-gearbox.png`, replace the old toolpath picture with `screenshot-toolpaths.png`, keep the other four.
5. Remove the 0.3.x note about Copilot errors from the notes for testers, if there is one.
6. Afterwards, check that the version that was live is still live, and note the submission time.
