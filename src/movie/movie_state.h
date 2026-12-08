// Which movie the game started last (movie_debug.cpp's play-movie hook)

#pragma once

namespace sst::movie
{
  // The title screen's clouds (resource/movie/Clouds.sfd) are the movie playing: the last movie started (phones: it alone covers the screen)
  bool CloudsPlaying();
}