#pragma once

#include "MAIR/MAIR.h"

namespace mair {

inline bool haveCompatibleMotionProperties(const Observation &LHS,
                                           const Observation &RHS) {
  return &LHS.getMemoryObject() == &RHS.getMemoryObject() &&
         LHS.isMergeable() && RHS.isMergeable() && LHS.isMovable() &&
         RHS.isMovable() && LHS.getLevel() == RHS.getLevel();
}

inline bool isEquivalentMovableObservation(const Observation &LHS,
                                           const Observation &RHS) {
  return haveCompatibleMotionProperties(LHS, RHS) &&
         LHS.getRegion() == RHS.getRegion();
}

/// The first observation of \p PP that is equivalent to \p Needle, if any.
inline Observation *
findEquivalentMovableObservation(ProgramPoint &PP, const Observation &Needle) {
  for (Observation &Obs : PP)
    if (isEquivalentMovableObservation(Obs, Needle))
      return &Obs;
  return nullptr;
}

} // namespace mair
