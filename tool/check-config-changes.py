#!/usr/bin/env python3
"""Does each Android manifest keep every configuration change to itself?

A change the activity does not list has Android make the activity again, and
Qt answers that by restarting the program: every session in it is gone. Qt's
template lists the changes of some years ago, and Android adds new ones --
picking a wallpaper became one (project.md sec 8.2). So the list is compared
with the SDK the package is built against, which names them all.

    check-config-changes.py <attrs_manifest.xml of the platform> <manifest>...
"""

import sys
import xml.etree.ElementTree as tree

ANDROID = '{http://schemas.android.com/apk/res/android}'


def known_changes(path):
	for attribute in tree.parse(path).iter('attr'):
		if attribute.get('name') == 'configChanges':
			flags = [flag.get('name') for flag in attribute.iter('flag')]
			if flags:
				return flags
	return []


def main(arguments):
	if len(arguments) < 2:
		print(__doc__, file=sys.stderr)
		return 2
	known = known_changes(arguments[0])
	if not known:
		print('check-config-changes: no configChanges in %s' % arguments[0], file=sys.stderr)
		return 2

	bad = 0
	for path in arguments[1:]:
		activities = list(tree.parse(path).iter('activity'))
		if not activities:
			print('check-config-changes: no activity in %s' % path, file=sys.stderr)
			bad += 1
		for activity in activities:
			listed = (activity.get(ANDROID + 'configChanges') or '').split('|')
			missing = [name for name in known if name not in listed]
			if missing:
				print('check-config-changes: %s: %s ends every session on: %s'
				      % (path, activity.get(ANDROID + 'name'), ' '.join(missing)), file=sys.stderr)
				bad += 1
	return 1 if bad else 0


if __name__ == '__main__':
	sys.exit(main(sys.argv[1:]))
