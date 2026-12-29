#pragma once
// beside winemetal.h and not in it: the codegen id covers that file (tools/codegen_id.py), so a line changed there
// empties every shader cache. its MTLBinaryArchive_add is this one's declaration of before, and goes with the next
// change of the converter's
#include "winemetal.h"

#ifdef __cplusplus
extern "C" {
#endif

// adds a pipeline made with keep_for_binary_archive to the archive, once: what was kept goes with the add. false when
// Metal did not take it, with its error. one add to an archive at a time, and none while it is written: adds of the
// same function from two threads leave the archive with an entry Metal faults on, then or when it writes the archive
// (macOS 27.3, -[MTLBinaryEntry internalInitWithData:reflectionBlock:binaryPosition:])
WINEMETAL_API bool MTLBinaryArchive_addPipeline(obj_handle_t archive, obj_handle_t pipeline, obj_handle_t *err_out);

#ifdef __cplusplus
}
#endif
