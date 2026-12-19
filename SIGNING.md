# SignPath setup

This workflow validates GitHub origin verification and signing with the
self-signed test certificate. Its distributable output is `CheekyCompanionSetup.exe`.

## Account and project

1. Accept the OSS organization invitation before confirming the CI user's email.
2. Use the existing project with slug `CheekyFoveatedDLSS` and signing policy
   `test-signing`. Leave `release-signing` alone while its certificate is pending.
3. Under **Trusted Build Systems**, link **GitHub.com** to the project. If it is
   missing, add the predefined GitHub.com trusted build system at organization
   level first. The GitLab.com link does not cover GitHub Actions.
4. Install the [SignPath GitHub App](https://github.com/apps/signpath) for
   `ClarkCheekyKent/CheekyFoveatedDLSS` if needed for your organization setup.
5. Set the artifact configuration with slug **`binaries`** to the custom XML
   from [.github/signpath/binaries.xml](.github/signpath/binaries.xml).
   It signs seven explicitly named files that Setup embeds, including Cheeky
   Companion itself. Set the configuration with slug **`installer`** using
   [.github/signpath/installer.xml](.github/signpath/installer.xml).
   Check that the `test-signing` policy allows both configurations.
6. Confirm the CI user's email, grant it submitter access to the test signing
   policy, and create its API token. Keep the token out of chat and source files.

## GitHub configuration

In repository **Settings > Secrets and variables > Actions**, set:

| Kind | Name | Value |
| --- | --- | --- |
| Variable | `SIGNPATH_ORGANIZATION_ID` | Organization ID from SignPath (not the project slug) |
| Secret | `SIGNPATH_API_TOKEN` | API token for the CI submitter |

Commit the workflow, XML, and staging script to the default branch. Under
**Actions > SignPath test signing > Run workflow**, first leave **sign** disabled.
The workflow compiles production targets on a GitHub-hosted Windows runner and
uploads `CheekyCompanionSetup-unsigned` and `signpath-unsigned-binaries`. The binary ZIP is an artifact sample
you can upload to SignPath if you prefer generating a configuration from a sample;
ensure the resulting configuration uses the same exact file paths as the XML.

Run again with **sign** enabled after completing the portal configuration.
Approve the signing request in SignPath if the policy requires it. A successful
run performs these steps in order:

1. Sign the seven built binaries with the `binaries` configuration.
2. Check that every downloaded binary has an Authenticode signature and the same
   signer. Self-signed certificate trust failures are allowed for this test
   (`NotTrusted`, or the specific untrusted-root message reported as `UnknownError`);
   missing signatures, hash mismatches and other verification errors stop the job.
3. Build `CheekyCompanionSetup.exe` with the signed binaries and the OpenXR manifest,
   using Inno Setup supplied by the GitHub-hosted Windows image.
4. Sign the installer with the `installer` configuration in a second request.
5. Check the installer's signature and require the same certificate as the layer.
6. Copy the verified installer into the distribution artifact and check that its
   contents match the signed download.

Download `CheekyCompanionSetup-TEST-SIGNED` from the run and extract the single
`CheekyCompanionSetup.exe`. The workflow reads the signed files from the SignPath
download directory and keeps local Release builds separate.

Inspect both requests' origin metadata and the files' Digital Signatures
properties. The test certificate is self-signed and is not expected to be publicly
trusted by Windows. The artifact name identifies this as a test-signed build.

For a local configuration sample from existing Release outputs:

```powershell
./scripts/stage-signpath.ps1
```

This prints a unique `build/signpath-*.zip` path. Local samples help configure the
artifact format; they are not a substitute for a GitHub-built signing request.
In CI, upload the staged directory directly: `upload-artifact@v4` creates the ZIP.

## Production follow-up

After a successful test request, send Phillip the workflow/run and signing-request
links for the setup review. SignPath will arrange the production certificate.
Production signing still needs a release policy/workflow and verification of
public certificate trust; this workflow only requests `test-signing`.

## Local checks

Run `./tests/signpath_packaging_tests.ps1` to verify the single installer output,
its checksum, and rejection of bad signatures and missing inputs.
The test uses synthetic files and mocked certificate results for the successful
packaging path; it does not contact SignPath or prove real certificate validity.

References: [GitHub integration](https://docs.signpath.io/trusted-build-systems/github),
[artifact configuration](https://docs.signpath.io/artifact-configuration/),
[ZIP signing examples](https://docs.signpath.io/artifact-configuration/examples).
