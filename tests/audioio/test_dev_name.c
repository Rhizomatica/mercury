/* dev_name: Windows device names compared without the instance number
 * (audioio/dev_name.h). */
#include "unity.h"
#include "dev_name.h"

void setUp(void) {}
void tearDown(void) {}

/* K7EK 2026-12-15: the saved name (mini PC) and the one the desktop listed. */
void test_k7ek_codec_after_moving_computers(void)
{
    TEST_ASSERT_TRUE(dev_name_same_but_instance("TS-590SG RECEIVE  (USB Audio CODEC )",
                                                "TS-590SG RECEIVE (6- USB Audio CODEC )"));
    TEST_ASSERT_TRUE(dev_name_same_but_instance("TS-590SG TRANSMIT  (USB Audio CODEC )",
                                                "TS-590SG TRANSMIT (6- USB Audio CODEC )"));
}

/* Renumbered both ways, two-digit numbers, case. */
void test_instance_renumbered(void)
{
    TEST_ASSERT_TRUE(dev_name_same_but_instance("Microphone (2- USB Audio CODEC )",
                                                "Microphone (3- USB Audio CODEC )"));
    TEST_ASSERT_TRUE(dev_name_same_but_instance("Speakers (12- USB Audio CODEC )",
                                                "speakers (USB AUDIO CODEC )"));
}

/* Receive is not transmit, and a different device is a different device. */
void test_other_devices_do_not_match(void)
{
    TEST_ASSERT_FALSE(dev_name_same_but_instance("TS-590SG RECEIVE (USB Audio CODEC )",
                                                 "TS-590SG TRANSMIT (6- USB Audio CODEC )"));
    TEST_ASSERT_FALSE(dev_name_same_but_instance("Microphone (USB Audio CODEC )",
                                                 "Microphone (Realtek High Definition Audio)"));
    TEST_ASSERT_FALSE(dev_name_same_but_instance("", "Microphone (2- USB Audio CODEC )"));
    TEST_ASSERT_FALSE(dev_name_same_but_instance(NULL, "Microphone"));
}

/* Only "(<digits>- " opening the trailing group is the instance: digits
 * elsewhere, or without the dash and blank, are part of the name. */
void test_only_the_instance_number_is_dropped(void)
{
    TEST_ASSERT_FALSE(dev_name_same_but_instance("Line In (2 USB Audio CODEC )",
                                                 "Line In (USB Audio CODEC )"));
    TEST_ASSERT_FALSE(dev_name_same_but_instance("IC-7300 (USB Audio CODEC )",
                                                 "IC-7100 (USB Audio CODEC )"));
    TEST_ASSERT_FALSE(dev_name_same_but_instance("Mic (USB Audio CODEC 2)",
                                                 "Mic (USB Audio CODEC 3)"));
}

/* Review of #805 (rafael2k): a channel count, and a numbered endpoint label in
 * front of the device group, must not be taken for the instance number. */
void test_instance_only_in_trailing_group(void)
{
    TEST_ASSERT_FALSE(dev_name_same_but_instance("Line (2-Channel USB Audio)",
                                                 "Line (8-Channel USB Audio)"));
    TEST_ASSERT_FALSE(dev_name_same_but_instance("Radio (1- RX) (USB Audio CODEC)",
                                                 "Radio (2- RX) (6- USB Audio CODEC)"));
    TEST_ASSERT_TRUE(dev_name_same_but_instance("Radio (1- RX) (USB Audio CODEC)",
                                                "Radio (1- RX) (6- USB Audio CODEC)"));
    TEST_ASSERT_FALSE(dev_name_same_but_instance("Line (6-USB Audio CODEC)",
                                                 "Line (USB Audio CODEC)"));
    TEST_ASSERT_FALSE(dev_name_same_but_instance("Line (6- USB Audio CODEC) x",
                                                 "Line (USB Audio CODEC) x"));
}

void test_fold_output(void)
{
    char out[64];
    dev_name_fold("  TS-590SG   RECEIVE (6-  USB Audio CODEC )  ", out, sizeof(out));
    TEST_ASSERT_EQUAL_STRING("ts-590sg receive (usb audio codec )", out);
    dev_name_fold("Radio (1- RX) (2- USB (Audio) CODEC)", out, sizeof(out));
    TEST_ASSERT_EQUAL_STRING("radio (1- rx) (usb (audio) codec)", out);
    dev_name_fold("Microphone (2- USB Audio CODEC )", out, 8);
    TEST_ASSERT_EQUAL_STRING("microph", out);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_k7ek_codec_after_moving_computers);
    RUN_TEST(test_instance_renumbered);
    RUN_TEST(test_other_devices_do_not_match);
    RUN_TEST(test_only_the_instance_number_is_dropped);
    RUN_TEST(test_instance_only_in_trailing_group);
    RUN_TEST(test_fold_output);
    return UNITY_END();
}
