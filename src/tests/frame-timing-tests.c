#include "frame-timing-utils.h"

int
main (void)
{
  g_assert_cmpint (calculate_sync_delay_us (2000, 16667), ==, 2000);
  g_assert_cmpint (calculate_sync_delay_us (2000, 6944), ==, 2000);
  g_assert_cmpint (calculate_sync_delay_us (2000, 4167), ==, 2000);
  g_assert_cmpint (calculate_sync_delay_us (2000, 4000), ==, 2000);
  g_assert_cmpint (calculate_sync_delay_us (2000, 2778), ==, 1389);
  g_assert_cmpint (calculate_sync_delay_us (2000, 2083), ==, 1041);
  g_assert_cmpint (calculate_sync_delay_us (2000, 2000), ==, 1000);
  g_assert_cmpint (calculate_sync_delay_us (2000, 1851), ==, 925);
  g_assert_cmpint (calculate_sync_delay_us (2000, 1388), ==, 694);
  g_assert_cmpint (calculate_sync_delay_us (2000, 1000), ==, 500);
  g_assert_cmpint (calculate_sync_delay_us (2000, 0), ==, 2000);
  g_assert_cmpint (calculate_sync_delay_us (-1000, 1851), ==, -1000);
  g_assert_cmpint (calculate_sync_delay_us (0, 1851), ==, 0);
  g_assert_cmpint (calculate_sync_delay_us (2000, 1), ==, 0);

  g_print ("SUCCESS: All 14 frame timing tests passed.\n");
  return 0;
}
