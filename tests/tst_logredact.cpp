// Shared/logredact.h: what a shared log keeps of phone numbers and message IDs.
#include "gtest/gtest.h"
#include "logredact.h"

using sup::logredact::redactIds;

TEST(LogRedact, JidsKeepTheirEnds)
{
    EXPECT_EQ("presence subscribe 790******67@s.whatsapp.net", redactIds("presence subscribe 79001234567@s.whatsapp.net"));
    EXPECT_EQ("to='112*********96@lid'", redactIds("to='11223344556696@lid'"));
    EXPECT_EQ("790******67:12@s.whatsapp.net", redactIds("79001234567:12@s.whatsapp.net"));  // the device is kept
    EXPECT_EQ("120************22@g.us", redactIds("12036300000001122@g.us"));
    EXPECT_EQ("790******67-170*****52@g.us", redactIds("79001234567-1700000052@g.us"));  // an old group: creator-time
    EXPECT_EQ("status@broadcast", redactIds("status@broadcast"));
    EXPECT_EQ("100@s.whatsapp.net", redactIds("100@s.whatsapp.net"));   // too short to be anyone's
}

TEST(LogRedact, PlusNumbers)
{
    EXPECT_EQ("call +790******67 now", redactIds("call +79001234567 now"));
    EXPECT_EQ("a+b 1+2", redactIds("a+b 1+2"));
}

TEST(LogRedact, MessageIds)
{
    EXPECT_EQ("<item id='3AE2**************1C'/>", redactIds("<item id='3AE2153DDE88B9DDE61C'/>"));
    EXPECT_EQ("3EB0**************************99", redactIds("3EB0AABBCCDDEEFF0011223344556699"));
    EXPECT_EQ("tag 3e3144bf0a3f43b3", redactIds("tag 3e3144bf0a3f43b3"));   // supd's toast tag: lowercase
    EXPECT_EQ("commit seq 1797451314114 ops 1", redactIds("commit seq 1797451314114 ops 1"));  // digits only
    EXPECT_EQ("WA Web version 2 3000 1059381131", redactIds("WA Web version 2 3000 1059381131"));
    EXPECT_EQ("XX3AE2153DDE88B9DDE61C", redactIds("XX3AE2153DDE88B9DDE61C"));  // inside a longer word
}
