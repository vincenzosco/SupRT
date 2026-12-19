//
// LogExport.h
// supd.log and core.log (LocalFolder\sup\logs) copied into the phone's
// Documents\Sup logs at every cold start, named by the time so none is
// overwritten; the last five launches' are kept. A phone that supd put into a boot loop (issue #2) shows its
// LocalFolder to no one: mass storage mode refuses its ACL and ISETool needs
// a developer's PC, while Documents opens over USB and in the phone's Files.
//
// The logs are read through Win32 with every share flag: supd and the core
// hold them open for writing, which a StorageFile copy would be refused.
// Documents takes only the file types the manifest declares, hence .log there.
// Phone numbers and message IDs are masked once more on the way
// (Shared/logredact.h): lines older than the masking are copied too.
// All of it runs off the UI thread; a failure only goes to the debugger.
//

#pragma once

namespace Sup
{
	namespace Services
	{
		namespace LogExport
		{
			void Run();
		}
	}
}
