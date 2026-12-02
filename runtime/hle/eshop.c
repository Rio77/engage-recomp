// Nintendo eShop pages. On the Switch nn::ec::ShowShop* opens the eShop (a library applet) and returns when the player
// closes it; our am service has no applets, so the SDK waited forever for one (title screen, "Contenido adicional").
// There is no eShop here: every page the game can ask for returns at once, as if the player had opened and closed it.
// The functions return nothing. (Debugging: LARECOMP_HLE_SKIP=ShowShop gives the SDK's back.)
#include "../hle.h"

static void no_eshop(const char *page) { LOG("[eshop] %s: not available, ignored\n", page); }

#define NO_ESHOP(sym, fn) HLE_FUNC(sym, fn) { (void)c; no_eshop(#fn); }
NO_ESHOP("_ZN2nn2ec19ShowShopProductListEPKNS0_5NsUidEiPKc", shop_product_list_1)
NO_ESHOP("_ZN2nn2ec19ShowShopProductListEPKNS0_5NsUidEiPKcRKNS_7account10UserHandleE", shop_product_list_2)
NO_ESHOP("_ZN2nn2ec22ShowShopEnterCodeSceneERKNS_7account10UserHandleE", shop_enter_code_scene_3)
NO_ESHOP("_ZN2nn2ec22ShowShopEnterCodeSceneEv", shop_enter_code_scene_4)
NO_ESHOP("_ZN2nn2ec22ShowShopProductDetailsENS0_5NsUidE", shop_product_details_5)
NO_ESHOP("_ZN2nn2ec22ShowShopProductDetailsENS0_5NsUidERKNS_7account10UserHandleE", shop_product_details_6)
NO_ESHOP("_ZN2nn2ec24ShowShopAddOnContentListENS_13ApplicationIdE", shop_add_on_content_list_7)
NO_ESHOP("_ZN2nn2ec24ShowShopAddOnContentListENS_13ApplicationIdERKNS_7account10UserHandleE", shop_add_on_content_list_8)
NO_ESHOP("_ZN2nn2ec24ShowShopSubscriptionListENS_13ApplicationIdE", shop_subscription_list_9)
NO_ESHOP("_ZN2nn2ec24ShowShopSubscriptionListENS_13ApplicationIdERKNS0_8CourseIdE", shop_subscription_list_10)
NO_ESHOP("_ZN2nn2ec24ShowShopSubscriptionListENS_13ApplicationIdERKNS0_8CourseIdERKNS_7account10UserHandleE", shop_subscription_list_11)
NO_ESHOP("_ZN2nn2ec24ShowShopSubscriptionListENS_13ApplicationIdERKNS_7account10UserHandleE", shop_subscription_list_12)
NO_ESHOP("_ZN2nn2ec26ShowShopConsumableItemListENS_13ApplicationIdE", shop_consumable_item_list_13)
NO_ESHOP("_ZN2nn2ec26ShowShopConsumableItemListENS_13ApplicationIdERKNS_7account10UserHandleE", shop_consumable_item_list_14)
NO_ESHOP("_ZN2nn2ec28ShowShopConsumableItemDetailENS_13ApplicationIdERKNS0_12ConsumableIdENS0_5NsUidE", shop_consumable_item_detail_15)
NO_ESHOP("_ZN2nn2ec28ShowShopConsumableItemDetailENS_13ApplicationIdERKNS0_12ConsumableIdENS0_5NsUidERKNS_7account10UserHandleE", shop_consumable_item_detail_16)
NO_ESHOP("_ZN2nn2ec30ShowShopApplicationInformationENS_13ApplicationIdE", shop_application_information_17)
NO_ESHOP("_ZN2nn2ec30ShowShopApplicationInformationENS_13ApplicationIdERKNS_7account10UserHandleE", shop_application_information_18)
