#pragma once
// DLSS Frame Generation's multiplier: how many pictures are shown for each one the game draws. A game whose menu only
// switches Frame Generation on gets 2x. It does so with Streamline's slDLSSGSetOptions, and the add-on puts the user's
// number into that call. How far it goes depends on the card and on NVIDIA's nvngx_dlssg.dll (an old one makes 2x only):
// a newer one that NVIDIA has already downloaded to this PC then takes the place of the game's.

namespace r2w::multiplier {

constexpr int kMost = 6;

enum class File {
    unknown,
    newest,  // nothing newer than the loaded file is on this PC
    newer,   // there is, and it has not been needed yet
    placed,  // it is in the game's folder and counts from the game's next start
    failed,  // it could not be put there (see the log)
};

struct State {
    bool found = false;  // the game has Streamline's Frame Generation
    int asked = 0;       // the game's own multiplier (0: Frame Generation is off)
    int most = 0;        // as far as the card goes with the loaded file (0: not known yet)
    File file = File::unknown;
};
State state();

void poll();     // finds the functions and files (present thread, now and then)
void refresh();  // for games that set their options only once (the game's thread, once for each of its frames)

}  // namespace r2w::multiplier
