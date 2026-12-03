#!/usr/bin/env python3
# Copyright (c) 2026 Plan-B Foundation
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.

"""Create one signed CI draft from this run's validated release outputs."""

import argparse
import importlib.util
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

spec = importlib.util.spec_from_file_location('draft', Path(__file__).with_name('create-draft.py'))
draft = importlib.util.module_from_spec(spec)
spec.loader.exec_module(draft)


def verify_signature(manifest, signature, public_key, fingerprint, home):
    if not re.fullmatch(r'[0-9A-F]{40}', fingerprint):
        raise ValueError('Invalid expected signing fingerprint')
    environment = {**os.environ, 'GNUPGHOME': str(home)}
    home.mkdir(mode=0o700)
    imported = draft.run(['gpg', '--batch', '--with-colons', '--import-options', 'show-only',
                          '--import', str(public_key)], env=environment)
    fingerprints = [line.split(':')[9] for line in imported.splitlines() if line.startswith('fpr:')]
    if not fingerprints or fingerprints[0] != fingerprint:
        raise ValueError('Release public key differs from expected fingerprint')
    draft.run(['gpg', '--batch', '--import', str(public_key)], env=environment)
    status = draft.run(['gpg', '--batch', '--status-fd=1', '--verify', str(signature), str(manifest)], env=environment)
    valid = [line.split() for line in status.splitlines() if line.startswith('[GNUPG:] VALIDSIG ')]
    if len(valid) != 1 or fingerprint not in (valid[0][2], valid[0][-1]):
        raise ValueError('Manifest signature does not match expected release key')


def create(args):
    expected = {*draft.PACKAGE_NAMES, f'bitcoin-roots-{args.tag[1:]}.patch', 'SHA512SUMS', 'SHA512SUMS.asc'}
    if not args.assets.is_dir() or args.assets.is_symlink() or set(p.name for p in args.assets.iterdir()) != expected:
        raise ValueError(f'Signed CI draft requires exactly {len(expected)} release assets')
    for path in args.assets.iterdir():
        if path.is_symlink() or not path.is_file() or not path.stat().st_size:
            raise ValueError('Release asset must be a nonempty regular file')
    if not re.fullmatch(r'[1-9][0-9]*', args.run_id):
        raise ValueError('CI run identity must be a positive integer')
    args.commit = draft.run(['git', 'rev-parse', 'HEAD^{commit}'])
    with tempfile.TemporaryDirectory(prefix='roots-signed-ci-draft-') as temporary_dir:
        temporary = Path(temporary_dir)
        unsigned = temporary / 'unsigned'
        unsigned.mkdir()
        for name in expected - {'SHA512SUMS.asc'}:
            shutil.copyfile(args.assets / name, unsigned / name)
        template = args.notes.read_text()
        notes = temporary / 'notes.md'
        notes.write_text(template.rstrip() + '\n\n## Authenticated origin\n\n'
                         f'Download the [release public key](https://raw.githubusercontent.com/{args.repository}/{args.tag}/'
                         'contrib/release/bitcoin-roots-release-key.asc). '
                         "Cross-check the fingerprint on [Jaromil's signing-key page](https://jaromil.dyne.org/).\n\n"
                         f'Check that the primary fingerprint is `{args.fingerprint}` before importing the key.\n\n'
                         '```sh\ngpg --show-keys --with-fingerprint bitcoin-roots-release-key.asc\n```\n\n'
                         'Download `SHA512SUMS` and `SHA512SUMS.asc` from this release into the same directory.\n\n'
                         '```sh\ngpg --import bitcoin-roots-release-key.asc\n'
                         'gpg --verify SHA512SUMS.asc SHA512SUMS\n```\n\n'
                         'Confirm GPG reports a good signature from the fingerprint above. '
                         "Then compare your package's SHA-512 digest with its entry in `SHA512SUMS`. "
                         'Jaromil also uses this key to sign Roots patch commits.\n\n'
                         f'[The release build](https://github.com/{args.repository}/actions/runs/{args.run_id}) '
                         f'produced {len(draft.PACKAGE_NAMES)} packages from commit `{args.commit}`. '
                         "Each includes the project's COPYING file. Verify the Git tag separately. "
                         'macOS apps use ad-hoc signatures without Developer ID signing or notarisation. '
                         'Windows executables are unsigned.\n')
        args.assets = unsigned
        args.notes = notes
        args.manifest_sha512 = draft.digest(unsigned / 'SHA512SUMS', 'sha512')
        args.notes_sha256 = draft.digest(notes, 'sha256')
        snapshot = temporary / 'snapshot'
        snapshot.mkdir()
        names, patch, snapshot_notes = draft.snapshot_packet(args, snapshot)
        # snapshot_packet validates every checksum, canonical COPYING and archive safety.
        signature = snapshot / 'SHA512SUMS.asc'
        shutil.copyfile(Path(args.original_assets) / signature.name, signature)
        # GnuPG's Unix sockets have a short platform path limit. Keep its home
        # out of the nested packet snapshot, even when TMPDIR is workspace-owned.
        with tempfile.TemporaryDirectory(prefix='roots-gpg-') as verification:
            verification_home = Path(verification) / 'g'
            try:
                verify_signature(snapshot / 'SHA512SUMS', signature, args.public_key, args.fingerprint, verification_home)
            finally:
                subprocess.run(['gpgconf', '--homedir', str(verification_home), '--kill', 'gpg-agent'],
                               check=False, capture_output=True)
        tag_object, core_version = draft.validate_source(args, snapshot / patch, temporary)
        # Refresh identities/inventory only after all slow local checks. Existing
        # drafts/public releases fail; an interrupted create is inspected by an operator.
        draft.validate_remote(args, tag_object, core_version)
        command = ['gh', 'release', 'create', args.tag, '--repo', args.repository, '--draft', '--verify-tag',
                   '--title', f'Bitcoin Roots {args.tag}', '--notes-file', str(snapshot_notes)]
        if re.search(r'rc[0-9]+-roots\.', args.tag):
            command.append('--prerelease')
        command.extend(str(snapshot / name) for name in sorted([*names, signature.name]))
        print(draft.run(command))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('tag', 'repository', 'fingerprint', 'run-id'):
        parser.add_argument('--' + name, required=True)
    for name in ('assets', 'notes', 'public-key'):
        parser.add_argument('--' + name, required=True, type=Path)
    args = parser.parse_args()
    args.original_assets = args.assets
    try:
        create(args)
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        parser.exit(1, f'{error}\n')


if __name__ == '__main__':
    main()
